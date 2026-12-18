/*
 * networkd - network manager for the Ferguson Ariva 54 (ALi C3503D) Linux port.  One process,
 * no busybox: reads the receiver's own settings (SYSTEM_DATA record in the last 64 KiB of the
 * "userdb" partition, docs/research/a54_settings.md), keeps the saved Wi-Fi networks (as many as
 * the original firmware: 3, in their stored order), and brings the network up:
 *   - interface: eth0 with a cable, else wlan0, else eth0 without a cable; both are watched all the
 *     time (rtnetlink link events + a 1 s check): eth0 is there from boot or never, wlan0 (USB) comes
 *     and goes. Switch over when wlan0 appears/disappears or the cable is (un)plugged; never exits;
 *   - Wi-Fi (nl80211, cfg80211 SME): scan, first saved network in range, Open or WPA2-PSK/CCMP
 *     (optional MFP), own supplicant (wpa.c), GTK rekey, reconnect after a disconnect;
 *   - address: own DHCP client (dhcp.c) or the static settings; ioctl (netcfg.c), resolv.conf.
 * WEP, TKIP and WPA1 are not supported (such saved networks are skipped).
 *   - control: the UNIX socket /run/networkd.sock (ctl.c, protocol in proto.h; client: network.c) in the same
 *     poll() loop, no threads: status, scan, saved networks, connect/disconnect, DHCP/static, interface
 *     choice, events.  Changes live in RAM only (the flash settings are never written).  The snapshot file
 *     /run/networkd.status stays as it was.
 *
 * networkd takes no arguments; the settings come from /dev/mtd7 @0xF0000.  The host tests (-DNETWORKD_TEST) take
 * -f FILE -o OFFSET (a whole .abs: -o 0x7F0000), -i IF (force the interface), -p (print the settings and exit) and -s
 * (show secrets when printing).
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>			/* rename() only: output goes through out.c */
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "ctl.h"
#include "dhcp.h"
#include "netcfg.h"
#include "nl.h"
#include "out.h"
#include "wpa.h"
#ifdef WPA_EXT_AKM
#include "ec.h"
#endif
#ifdef NETWORKD_OWE
#include "owe.h"
#endif
#ifdef NETWORKD_WPA3
#include "wpa3.h"
#endif

#define SECTOR		0x10000
#define REC_START	0x12345678u
#define REC_END		0x87654321u
#define MAX_AP		3			/* as the original firmware */
#define ENC_NONE	0
#define ENC_WPA2_AES	6
#define ENC_WPA2_MIXED	8			/* WPA2PSK_TKIPAES: we use CCMP */

struct ap { char ssid[33]; uint32_t enc; char key[137]; uint8_t pmk[32]; };
struct cfg {
	unsigned n;
	int use_last, dhcp;
	uint32_t ip, mask, gw, dns[2];		/* network byte order */
	char name[33];
	int n_ap;
	struct ap ap[MAX_AP];
};

static int show;

static const char *enc_name(uint32_t e)
{
	static const char *n[] = { "NONE", "OPEN_WEP", "SHARED_WEP", "WPAPSK_TKIP", "WPAPSK_AES",
				   "WPA2PSK_TKIP", "WPA2PSK_AES", "WPAPSK_TKIPAES", "WPA2PSK_TKIPAES" };
	return e < sizeof(n) / sizeof(n[0]) ? n[e] : "?";
}

static int supported(uint32_t e) { return e == ENC_NONE || e == ENC_WPA2_AES || e == ENC_WPA2_MIXED; }

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void cstr(char *dst, const uint8_t *src, size_t max)
{
	size_t i;

	for (i = 0; i < max && src[i]; i++)
		dst[i] = (char)src[i];
	dst[i] = 0;
}

static int load(const char *file, long off, struct cfg *c)
{
	static uint8_t s[SECTOR];
	static const unsigned sizes[] = { 5356, 5372, 5380 };
	const uint8_t *d = NULL;
	unsigned o = 0, k, wifi;
	int fd = open(file, O_RDONLY);

	if (fd < 0 || pread(fd, s, SECTOR, off) != SECTOR) {
		warn("networkd: cannot read %s @0x%lx: %s\n", file, off, strerror(errno));
		return -1;
	}
	close(fd);
	memset(c, 0, sizeof(*c));
	while (o + 8 < SECTOR && le32(s + o) == REC_START) {	/* the newest complete record */
		for (k = 0; k < 3; k++)
			if (o + 8 + sizes[k] <= SECTOR && le32(s + o + 4 + sizes[k]) == REC_END)
				break;
		if (k == 3)
			break;
		c->n = sizes[k];
		d = s + o + 4;
		o += sizes[k] + 8;
	}
	if (!d) {
		warn("networkd: no settings record: DHCP, no Wi-Fi networks\n");
		c->dhcp = 1;
		return 0;
	}
	/* IP_CFG (SDK system_data.h) at 0xFE0 in every build, fields in memory = network order */
	c->use_last = d[0xFE0] & 1;
	c->dhcp = le32(d + 0xFE4) != 0 || !c->use_last;
	memcpy(&c->ip, d + 0xFE8, 4);
	memcpy(&c->mask, d + 0xFEC, 4);
	memcpy(&c->gw, d + 0xFF0, 4);
	memcpy(&c->dns[0], d + 0xFF4, 4);
	memcpy(&c->dns[1], d + 0xFF8, 4);
	/* vendor fields after 0x109C sit 0x10 lower in the 5356 build (no mgcamd flags) */
	cstr(c->name, d + (c->n == 5356 ? 0x1092 : 0x10A2), 32);
	wifi = c->n == 5356 ? 0x1250 : 0x1260;
	c->n_ap = le32(d + wifi) & 0xF;
	if (c->n_ap > MAX_AP)
		c->n_ap = 0;				/* firmware: bad header -> list cleared */
	for (k = 0; k < (unsigned)c->n_ap; k++) {
		const uint8_t *e = d + wifi + 4 + 0xB4 * k;	/* wifi_ap_info: ssid[32] enc u32 key_idx pwd[136] */

		cstr(c->ap[k].ssid, e, 32);
		c->ap[k].enc = le32(e + 0x20);
		cstr(c->ap[k].key, e + 0x25, 136);
	}
	return 0;
}

static void print_cfg(const struct cfg *c)
{
	char a[4][16];
	int i;

	nc_ipstr(c->ip, a[0]); nc_ipstr(c->mask, a[1]); nc_ipstr(c->gw, a[2]); nc_ipstr(c->dns[0], a[3]);
	say("settings: N=%u, STB name \"%s\", %s", c->n, c->name, c->dhcp ? "DHCP\n" : "static ");
	if (!c->dhcp)
		say("%s/%s gw %s dns %s\n", show ? a[0] : "*", show ? a[1] : "*", show ? a[2] : "*", show ? a[3] : "*");
	say("wifi networks: %d\n", c->n_ap);
	for (i = 0; i < c->n_ap; i++)
		say("  %d: \"%s\" %s key %s%s\n", i + 1, show ? c->ap[i].ssid : "*", enc_name(c->ap[i].enc),
		       show ? c->ap[i].key : (c->ap[i].key[0] ? "*" : "-"), supported(c->ap[i].enc) ? "" : " (unsupported, skipped)");
}

static int urandom(uint8_t *b, size_t n)
{
	int fd = open("/dev/urandom", O_RDONLY);
	ssize_t r = fd < 0 ? -1 : read(fd, b, n);

	if (fd >= 0)
		close(fd);
	return r == (ssize_t)n ? 0 : -1;
}

static time_t mono(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec;
}

/* ---- state ---- */
enum { S_LINK, S_SCAN, S_CONNECT, S_HANDSHAKE, S_UP, S_WAIT, S_NONE };
static const char *const sname[] = { "link", "scan", "connect", "handshake", "up", "wait", "none" };

static struct {
	struct cfg c;
	const char *ifn;		/* NULL: no interface (waiting for a hot-plug) */
	const char *force;		/* -i */
	int ifindex, wifi, state;
	int nl_ok;			/* nl80211 sockets open (once, on the first Wi-Fi interface) */
	int pmk_ok;			/* PMKs of the saved networks computed (once, likewise) */
	time_t retry_at;		/* attach failed: try again after this */
	time_t deadline;
	uint8_t mac[6];
	struct nl nl;
	int eapol;
	int cur;			/* index of the network being tried */
	struct bss bss;
	struct wpa wpa;
	struct dhcp dhcp;
	int dhcp_on;
	int roam;			/* a background scan for a better AP of the same network */
	int roam_to;			/* connect to st.bss.bssid (roaming target) */
	time_t status_at;
	char last[64];			/* last event, for the status file */
	int held;			/* "disconnect": stay off until connect/reconnect */
	int pref;			/* "connect N": only saved network pref (-1: any, in the stored order) */
	int ctl;			/* control socket (-1: none yet) */
	time_t ctl_retry, scan_until;	/* control socket retry; end of the wait for a "scan" */
#ifdef WPA_EXT_AKM
	unsigned no_ext;		/* saved networks whose SAE / OWE attempts failed: WPA2-PSK / open for them until the link is up */
	unsigned ext_ok;		/* saved networks seen with a working SAE / OWE or a Transition Disable KDE: never WPA2-PSK /
					 * open again (until networkd restarts) */
	uint8_t ext_fails[MAX_AP];	/* consecutive SAE / OWE failures that count toward the fallback */
	int ext;			/* the attempt in progress is SAE or OWE (a failure may fall back) */
#endif
#ifdef NETWORKD_OWE
	uint8_t owe_priv[EC_SCALAR], owe_pub[EC_POINT];
#endif
#ifdef NETWORKD_WPA3
	struct sae sae;
	int sae_stage;			/* SAE: 0 commit sent, 1 confirm sent, 2 done */
	int sae_tokens;			/* anti-clogging tokens answered in this attempt */
	int sae_resent;			/* confirms sent again for a repeated AP commit */
#endif
} st;

static struct bss scan_list[64];	/* one buffer for the pick, the roaming check and "scan" */

#define STATUS_FILE	"/run/networkd.status"
#define CQM_THOLD	-75		/* dBm: below it look for a better AP */
#define CQM_HYST	4
#define ROAM_GAIN	8		/* dB better than the current AP to move */

static void event(const char *fmt, const char *arg)
{
	fmt_sn(st.last, sizeof(st.last), fmt, arg);
	say("%s\n", st.last);
	st.status_at = 0;		/* rewrite the status file now */
}

/* the address in use: 1 and a[0..3] = ip, mask, gw, dns (as text), or 0 (none) */
static int addr_cur(char a[5][16], uint32_t *ip)
{
	int up = st.state == S_UP && (!st.c.dhcp || (st.dhcp_on && st.dhcp.state >= DHCP_BOUND));
	const uint32_t *dns = st.c.dhcp ? st.dhcp.dns : st.c.dns;

	*ip = up ? (st.c.dhcp ? st.dhcp.ip : st.c.ip) : 0;
	if (!a || !up)
		return up;
	nc_ipstr(*ip, a[0]);
	nc_ipstr(st.c.dhcp ? st.dhcp.mask : st.c.mask, a[1]);
	nc_ipstr(st.c.dhcp ? st.dhcp.router : st.c.gw, a[2]);
	nc_ipstr(dns[0], a[3]);
	nc_ipstr(dns[1], a[4]);
	return up;
}

#ifdef WPA_EXT_AKM
/* the security of the link for the status file */
static const char *sec_text(void)
{
	if (st.wpa.akm == WPA_AKM_SAE)
		return "wpa3-sae-ccmp";
	if (st.wpa.akm == WPA_AKM_OWE)
		return "owe";
	return st.c.ap[st.cur].enc == ENC_NONE ? "open" : "wpa2-psk-ccmp";
}
#define SEC_TEXT	sec_text()
#else
#define SEC_TEXT	(st.c.ap[st.cur].enc == ENC_NONE ? "open" : "wpa2-psk-ccmp")
#endif

/* key=value snapshot for other processes (cat /run/networkd.status); written atomically */
static void status_write(void)
{
	char a[5][16];
	uint32_t ip;
	int up = addr_cur(a, &ip);
	struct out o;
	int fd, bad;

	mkdir("/run", 0755);
	if ((fd = open(STATUS_FILE ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0)
		return;
	out_init(&o, fd);
	out_fmt(&o, "state=%s\ninterface=%s\nip_up=%d\naddress=%s\n", sname[st.state], st.ifn ? st.ifn : "none", up, st.c.dhcp ? "dhcp" : "static");
	if (up) {
		out_fmt(&o, "ip=%s\nnetmask=%s\ngateway=%s\ndns=%s %s\n", a[0], a[1], a[2], a[3], a[4]);
		if (st.c.dhcp)
			out_fmt(&o, "lease=%u\nlease_left=%ld\n", st.dhcp.lease,
				(long)(st.dhcp.bound_at + (time_t)st.dhcp.lease - mono()));
	}
	if (st.wifi) {
		if (st.state >= S_CONNECT && st.state <= S_UP) {
			const uint8_t *b = st.bss.bssid;
			struct sta s;

			out_fmt(&o, "ssid=%s\nbssid=%02x:%02x:%02x:%02x:%02x:%02x\nfreq=%u\nsecurity=%s\nmfp=%d\n", st.bss.ssid,
				b[0], b[1], b[2], b[3], b[4], b[5], st.bss.freq,
				SEC_TEXT, st.wpa.mfp ? 1 : 0);
			if (st.state == S_UP && !nl_get_station(&st.nl, st.ifindex, st.bss.bssid, &s))
				out_fmt(&o, "signal=%d\nsignal_avg=%d\ntx_rate=%d.%d\nrx_bytes=%u\ntx_bytes=%u\n"
					   "tx_retries=%u\ntx_failed=%u\nconnected_time=%u\n",
					s.signal, s.signal_avg, s.tx_rate / 10, s.tx_rate % 10, s.rx_bytes, s.tx_bytes,
					s.tx_retries, s.tx_failed, s.connected_time);
		}
	}
	out_fmt(&o, "last_event=%s\n", st.last);
	bad = out_flush(&o);
	close(fd);
	if (!bad)
		rename(STATUS_FILE ".tmp", STATUS_FILE);
	st.status_at = mono();
}

static void go(int s, int secs)
{
	if (st.state != s)
		say("state: %s -> %s\n", sname[st.state], sname[s]);
	st.state = s;
	st.deadline = mono() + secs;
	/* publish transitions immediately: poll() may not time out on no-MMU */
	status_write();
}

static void addr_down(void)
{
	if (st.dhcp_on)
		dhcp_stop(&st.dhcp);
	st.dhcp_on = 0;
	nc_route(st.ifn, 0);
	nc_addr(st.ifn, 0, 0);
}

static void addr_up(void)
{
	char a[16], m[16], g[16];

	if (st.dhcp_on) {			/* never leak the previous DHCP socket */
		dhcp_stop(&st.dhcp);
		st.dhcp_on = 0;
	}

	if (!st.c.dhcp) {
		nc_addr(st.ifn, st.c.ip, st.c.mask);
		nc_route(st.ifn, st.c.gw);
		nc_resolv(st.c.dns, 2);
		nc_ipstr(st.c.ip, a); nc_ipstr(st.c.mask, m); nc_ipstr(st.c.gw, g);
		say("ip: static %s/%s gw %s\n", show ? a : "*", show ? m : "*", show ? g : "*");
		return;
	}
	if (dhcp_start(&st.dhcp, st.ifindex, st.mac, st.c.name) == 0)
		st.dhcp_on = 1;
	else
		warn("networkd: dhcp: %s\n", strerror(errno));
}

static void dhcp_event(int ev)
{
	char a[16], m[16], g[16];

	if (ev == DHCP_EV_BOUND) {
		nc_addr(st.ifn, st.dhcp.ip, st.dhcp.mask);
		nc_route(st.ifn, st.dhcp.router);
		nc_resolv(st.dhcp.dns, 2);
		nc_ipstr(st.dhcp.ip, a); nc_ipstr(st.dhcp.mask, m); nc_ipstr(st.dhcp.router, g);
		say("dhcp: %s/%s gw %s, lease %u s\n", a, m, g, st.dhcp.lease);
	} else if (ev == DHCP_EV_LOST) {
		say("dhcp: lease lost\n");
		nc_route(st.ifn, 0);
		nc_addr(st.ifn, 0, 0);
	}
}

/* ---- Wi-Fi ---- */
#ifdef WPA_EXT_AKM
/* the AKM to use with saved network i on BSS b: SAE or OWE first (unless their attempts failed for this
 * network), else the WPA2-PSK one (2 or 6), 0 for open; -1: no match.  A network seen with a working SAE / OWE
 * never takes WPA2-PSK / open again: a forged beacon or a rogue AP without SAE would otherwise get a WPA2
 * handshake (an offline dictionary attack on the password) or an unencrypted link. */
static int bss_akm(int i, const struct ap *a, const struct bss *b)
{
	int ext = !(st.no_ext & 1u << i), only = !!(st.ext_ok & 1u << i);
	int psk = b->rsn_ok && b->akm;		/* a WPA2-PSK fallback exists (open: no privacy bit) */

	if (only || (a->enc == ENC_NONE ? b->privacy : !psk))
		ext = 1;			/* WPA3-only / OWE-only BSS: no fallback, so a failure does not rule SAE / OWE out */

	if (a->enc == ENC_NONE) {
#ifdef NETWORKD_OWE
		if (ext && b->rsn_ok && (b->akms & 1u << WPA_AKM_OWE))
			return WPA_AKM_OWE;
#endif
		return b->privacy || only ? -1 : 0;	/* an OWE BSS may set the privacy bit: only the OWE check above takes it */
	}
	if (!b->rsn_ok)
		return -1;			/* security does not match / no suite we know */
#ifdef NETWORKD_WPA3
	if (ext && b->mfpc && (b->akms & 1u << WPA_AKM_SAE))
		return WPA_AKM_SAE;		/* SAE needs PMF */
#endif
	return b->akm && !only ? b->akm : -1;
}

/* 2: SAE / OWE, 1: WPA2-PSK / open, 0: no match */
static int ext_rank(int akm)
{
	return akm < 0 ? 0 : akm == WPA_AKM_SAE || akm == WPA_AKM_OWE ? 2 : 1;
}

/* SAE / OWE before WPA2-PSK / open whatever the signal (a stronger forged or rogue BSS must not win), then
 * the stronger signal (1 dB steps) */
static int better(int i, const struct ap *a, const struct bss *x, const struct bss *y)
{
	int rx = ext_rank(bss_akm(i, a, x)), ry = ext_rank(bss_akm(i, a, y));

	if (rx != ry)
		return rx > ry;
	return x->signal_mbm / 100 > y->signal_mbm / 100;
}

/* how an SAE / OWE attempt failed: */
enum {
	EXT_NOCOUNT,	/* unauthenticated or caused by somebody else (deauth / disassociation, a forged frame):
			 * try SAE / OWE again */
	EXT_COUNT,	/* timeout, rejection, wrong confirm: EXT_TRIES in a row fall back to WPA2-PSK / open */
	EXT_LOCAL	/* the request could not even be made here (driver, no password): fall back now */
};
#define EXT_TRIES	3

/* an SAE / OWE attempt failed: maybe back to WPA2-PSK / open for this network (until the link is up), never
 * for a network seen with a working SAE / OWE */
static void ext_fail(int how)
{
	int i = st.cur;

#ifdef NETWORKD_OWE
	explicit_bzero(st.owe_priv, sizeof(st.owe_priv));
#endif
#ifdef NETWORKD_WPA3
	explicit_bzero(&st.sae, sizeof(st.sae));
#endif
	if (!st.ext)
		return;
	st.ext = 0;
	if (how == EXT_NOCOUNT || (st.ext_ok & 1u << i))
		return;
	if (how == EXT_COUNT && ++st.ext_fails[i] < EXT_TRIES) {
		say("wifi: WPA3/OWE attempt failed (%d of %d)\n", st.ext_fails[i], EXT_TRIES);
		return;
	}
	st.no_ext |= 1u << i;
	say("wifi: WPA3/OWE attempts failed, using WPA2-PSK / open for this network\n");
}

/* SAE / OWE worked for the current network (or its AP sent Transition Disable): no fallback from now on */
static void ext_good(void)
{
	st.ext_ok |= 1u << st.cur;
}

/* the link is up */
static void ext_link_up(void)
{
	if (st.ext)
		ext_good();			/* SAE / OWE link: no WPA2-PSK / open for this network any more */
	st.no_ext = 0;				/* SAE / OWE are tried again at the next connect */
	memset(st.ext_fails, 0, sizeof(st.ext_fails));
	st.ext = 0;
}
#endif

#ifdef WPA_EXT_AKM
static const char *akm_label(int akm)
{
	if (akm == WPA_AKM_SAE)
		return "WPA3-SAE/CCMP";
	if (akm == WPA_AKM_OWE)
		return "OWE";
	return akm ? "WPA2-PSK/CCMP" : "open";
}

#ifdef NETWORKD_WPA3
/* an SAE attempt failed: mac80211 and the AP drop the authentication; ext_fail() decides about WPA2-PSK */
static void sae_abort(int how)
{
	ext_fail(how);
	nl_deauth(&st.nl, st.ifindex, st.bss.bssid);
	go(S_WAIT, 3);
}

/* SAE: transaction 1 with our commit (status 126 for H2E), the anti-clogging token if the AP asked */
static int sae_send_commit(void)
{
	uint8_t body[4 + SAE_MSG_MAX];
	int st_code = st.sae.h2e ? SAE_ST_H2E : 0;

	body[0] = 1; body[1] = 0;
	body[2] = (uint8_t)st_code; body[3] = 0;
	return nl_auth_sae(&st.nl, st.ifindex, st.bss.bssid, st.bss.freq, st.c.ap[st.cur].ssid, body,
			   4 + sae_commit_msg(&st.sae, body + 4));
}

/* SAE: password element (H2E when the AP's RSNXE offers it, else hunting-and-pecking), commit; the AP's
 * answer comes as an AUTHENTICATE event */
static int sae_start(const struct ap *a)
{
	int r;

	if (!a->key[0])
		return -1;
	memset(&st.sae, 0, sizeof(st.sae));
	if (st.bss.h2e) {
		uint8_t pt[EC_POINT];

		r = sae_pt(pt, (const uint8_t *)a->ssid, strlen(a->ssid), a->key, NULL) ||
		    sae_pwe_h2e(&st.sae, pt, st.mac, st.bss.bssid);
		explicit_bzero(pt, sizeof(pt));
		if (!r && st.wpa.ie_len + 3 <= (int)sizeof(st.wpa.ie)) {	/* RSNXE, H2E: also in M2 */
			st.wpa.ie[st.wpa.ie_len++] = 244;
			st.wpa.ie[st.wpa.ie_len++] = 1;
			st.wpa.ie[st.wpa.ie_len++] = 0x20;
		}
	} else {
		r = sae_pwe(&st.sae, a->key, st.mac, st.bss.bssid);
	}
	if (r || sae_commit(&st.sae, urandom))
		return -1;
	st.sae_stage = 0;
	st.sae_tokens = 0;
	st.sae_resent = 0;
	return sae_send_commit();
}

/* our confirm (transaction 2, status 0) */
static int sae_send_confirm(void)
{
	uint8_t out[4 + SAE_CONFIRM_LEN];

	out[0] = 2; out[1] = 0; out[2] = 0; out[3] = 0;
	sae_confirm(&st.sae, out + 4);
	return nl_auth_sae(&st.nl, st.ifindex, st.bss.bssid, st.bss.freq, st.c.ap[st.cur].ssid, out, sizeof(out));
}

/* an SAE frame of the AP (AUTHENTICATE event): a token request, the commit answer, then the confirm.
 * As 802.11 12.4.8.6 says, a commit that fails the checks (a forged or reflected one) is dropped silently
 * and the AP's real one is still awaited; the AP's commit again after our confirm (it lost the confirm)
 * gets the confirm again.  Anything else is ignored. */
static void sae_rx(void)
{
	const uint8_t *f = st.nl.frame, *b;
	int n = st.nl.frame_len;
	uint16_t alg, seq, status;

	if (!n) {
		say("wifi: SAE: no answer from the AP\n");	/* mac80211: authentication timed out */
		goto fail;
	}
	if (n < 24 + 6 || memcmp(f + 10, st.bss.bssid, 6))	/* header: addr2 = the AP */
		return;
	b = f + 24;
	n -= 24 + 6;
	alg = (uint16_t)(b[0] | b[1] << 8);
	seq = (uint16_t)(b[2] | b[3] << 8);
	status = (uint16_t)(b[4] | b[5] << 8);
	if (alg != 3 || st.sae_stage > 1)	/* WLAN_AUTH_SAE, still in progress */
		return;
	if (seq == 1 && st.sae_stage == 0 && status == SAE_ST_TOKEN) {
		if (sae_set_token(&st.sae, b + 6, (size_t)n))
			return;				/* malformed: dropped */
		if (++st.sae_tokens > 3 || sae_send_commit())
			goto fail;
		say("wifi: SAE: the AP asked for an anti-clogging token, commit sent again\n");
	} else if (status != (seq == 1 && st.sae.h2e ? SAE_ST_H2E : 0)) {
		say("wifi: SAE: rejected by the AP (status %d)\n", status);
		goto fail;
	} else if (seq == 1 && st.sae_stage == 0) {
		if (sae_peer_commit(&st.sae, b + 6, (size_t)n, st.mac, st.bss.bssid)) {
			say("wifi: SAE: invalid commit dropped\n");
			return;
		}
		memcpy(st.wpa.pmk, st.sae.pmk, 32);
		if (sae_send_confirm())
			goto fail;
		st.sae_stage = 1;
	} else if (seq == 1) {			/* stage 1: the same commit again? */
		if (n < SAE_COMMIT_LEN || memcmp(b + 6 + 2, st.sae.p_scal, EC_SCALAR) ||
		    memcmp(b + 6 + 2 + EC_SCALAR, st.sae.p_elem + 1, 64) || ++st.sae_resent > 3)
			return;
		if (sae_send_confirm())
			goto fail;
	} else if (seq == 2 && st.sae_stage == 1 && n >= SAE_CONFIRM_LEN) {
		if (sae_check_confirm(&st.sae, b + 6)) {
			say("wifi: SAE: wrong confirm (wrong password?)\n");
			goto fail;
		}
		st.sae_stage = 2;
		ext_good();			/* the AP proved it knows the password with SAE */
		explicit_bzero(&st.sae, sizeof(st.sae));	/* the PMK is in st.wpa */
		if (nl_assoc(&st.nl, st.ifindex, st.bss.bssid, st.bss.freq, st.c.ap[st.cur].ssid, st.wpa.ie, st.wpa.ie_len))
			goto fail;
	}
	return;
fail:
	sae_abort(EXT_COUNT);
}
#endif

#ifdef NETWORKD_OWE
/* OWE: our DH element joins the RSN IE in CONNECT; the AP's comes back in the CONNECT event (RESP_IE) */
static int owe_start(const struct ap *a)
{
	uint8_t ie[128];
	int n = st.wpa.ie_len;

	if (ec_scalar(st.owe_priv, urandom) || ec_pubkey(st.owe_priv, st.owe_pub))
		return -1;
	memcpy(ie, st.wpa.ie, (size_t)n);
	n += owe_ie(ie + n, st.owe_pub);
	return nl_connect(&st.nl, st.ifindex, a->ssid, st.roam_to ? st.bss.bssid : NULL, st.bss.freq, ie, n,
			  st.wpa.akm, st.wpa.mfp);
}
#endif

/* the connect request for the attempt set up in st.wpa / st.bss */
static int wifi_connect(const struct ap *a)
{
#ifdef NETWORKD_WPA3
	if (st.wpa.akm == WPA_AKM_SAE)
		return sae_start(a);
#endif
#ifdef NETWORKD_OWE
	if (st.wpa.akm == WPA_AKM_OWE)
		return owe_start(a);
#endif
	return nl_connect(&st.nl, st.ifindex, a->ssid, st.roam_to ? st.bss.bssid : NULL, st.bss.freq, st.wpa.ie,
			  st.wpa.ie_len, st.wpa.akm, st.wpa.mfp);
}
#endif

#ifdef WPA_EXT_AKM
/* the RSN IE the AP of the new link announced, for the check of M3: from the scan, looked up again when
 * cfg80211 picked another AP of the network than the one in st.bss */
static void ap_rsn(void)
{
	const struct bss *b = &st.bss;
	int n, j;

	if (memcmp(st.nl.bssid, st.bss.bssid, 6)) {
		n = nl_get_scan(&st.nl, st.ifindex, scan_list, 64);
		for (b = NULL, j = 0; j < n; j++)
			if (!memcmp(scan_list[j].bssid, st.nl.bssid, 6))
				b = &scan_list[j];
	}
	st.wpa.ap_rsn_ok = b && b->rsn_ok;
	if (st.wpa.ap_rsn_ok)
		st.wpa.ap_rsn = b->rsn;
	else
		say("wifi: the AP's RSN IE is not known, M3 is not checked against it\n");
}
#endif

static int eapol_open(void)
{
	struct sockaddr_ll ll;
	int fd = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC, htons(ETH_P_PAE));

	memset(&ll, 0, sizeof(ll));
	ll.sll_family = AF_PACKET;
	ll.sll_protocol = htons(ETH_P_PAE);
	ll.sll_ifindex = st.ifindex;
	if (fd < 0)
		return -1;
	if (bind(fd, (struct sockaddr *)&ll, sizeof(ll))) {
		close(fd);
		return -1;
	}
	return fd;
}

static void eapol_send(const uint8_t *f, int len)
{
	struct sockaddr_ll ll;

	memset(&ll, 0, sizeof(ll));
	ll.sll_family = AF_PACKET;
	ll.sll_protocol = htons(ETH_P_PAE);
	ll.sll_ifindex = st.ifindex;
	ll.sll_halen = 6;
	memcpy(ll.sll_addr, st.bss.bssid, 6);
	sendto(st.eapol, f, (size_t)len, 0, (struct sockaddr *)&ll, sizeof(ll));
}

static void wifi_scan(void)
{
	const char *ss[MAX_AP];
	int i, n = 0;

	for (i = 0; i < st.c.n_ap; i++)
		if (supported(st.c.ap[i].enc))
			ss[n++] = st.c.ap[i].ssid;
	if (!n) {
		say("wifi: no supported saved network\n");
		go(S_WAIT, 3600);
		return;
	}
	if (nl_trigger_scan(&st.nl, st.ifindex, ss, n))
		say("wifi: scan request failed\n");
	go(S_SCAN, 10);
}

/* after the scan: the first saved network (in the stored order; "connect N": only that one) in range, best signal */
#ifdef WPA_EXT_AKM
static void wifi_pick(void)
{
	struct bss *list = scan_list;
	int n = nl_get_scan(&st.nl, st.ifindex, list, 64), i, j, best;

	say("wifi: %d networks in range\n", n < 0 ? 0 : n);
	for (i = 0; i < st.c.n_ap; i++) {
		const struct ap *a = &st.c.ap[i];
		int akm;

		if (!supported(a->enc) || (st.pref >= 0 && i != st.pref))
			continue;
		for (best = -1, j = 0; j < n; j++) {
			if (strcmp(list[j].ssid, a->ssid))
				continue;
			if (bss_akm(i, a, &list[j]) < 0)
				continue;		/* security does not match / no suite we know */
			if (best < 0 || better(i, a, &list[j], &list[best]))
				best = j;
		}
		if (best < 0)
			continue;
		st.cur = i;
		if (!st.roam_to)
			st.bss = list[best];		/* security parameters; the AP itself is cfg80211's choice */
		akm = bss_akm(i, a, &st.bss);
		if (akm < 0)
			continue;
		st.ext = akm == WPA_AKM_SAE || akm == WPA_AKM_OWE;
		memset(&st.wpa, 0, sizeof(st.wpa));
		if (akm) {
			int mfp = st.bss.mfpc, mfpr = 0;	/* MFP when the AP offers it */

			if (akm == WPA_AKM_SAE || akm == WPA_AKM_OWE) {
				mfp = 1;			/* SAE and OWE require PMF */
				mfpr = 1;
			}
			if (akm == WPA_AKM_PSK || akm == WPA_AKM_PSK_SHA256)
				memcpy(st.wpa.pmk, a->pmk, 32);
			memcpy(st.wpa.spa, st.mac, 6);
			st.wpa.akm = akm;
			st.wpa.mfp = mfp;
			st.wpa.ie_len = wpa_rsn_ie(st.wpa.ie, akm, mfp, mfpr);
		}
		say("wifi: connecting to \"%s\" (%s%s)%s\n", show ? a->ssid : "*", akm_label(akm),
		       st.wpa.mfp ? ", MFP" : "", st.roam_to ? ", roaming" : "");
		if (wifi_connect(a)) {
			say("wifi: connect request failed\n");
			if (st.ext) {
				ext_fail(EXT_LOCAL);
				if (ext_rank(bss_akm(i, a, &st.bss)) == 1)
					i--;		/* this saved network again: WPA2-PSK / open */
			}
			continue;
		}
		go(S_CONNECT, 15);
		return;
	}
	say("wifi: no saved network in range\n");
	go(S_WAIT, 10);
}

#else
static void wifi_pick(void)
{
	struct bss *list = scan_list;
	int n = nl_get_scan(&st.nl, st.ifindex, list, 64), i, j, best;

	say("wifi: %d networks in range\n", n < 0 ? 0 : n);
	for (i = 0; i < st.c.n_ap; i++) {
		const struct ap *a = &st.c.ap[i];

		if (!supported(a->enc) || (st.pref >= 0 && i != st.pref))
			continue;
		for (best = -1, j = 0; j < n; j++) {
			if (strcmp(list[j].ssid, a->ssid))
				continue;
			if (a->enc == ENC_NONE ? list[j].privacy : !list[j].rsn_ok)
				continue;		/* security does not match / no CCMP-PSK */
			if (best < 0 || list[j].signal_mbm > list[best].signal_mbm)
				best = j;
		}
		if (best < 0)
			continue;
		st.cur = i;
		if (!st.roam_to)
			st.bss = list[best];		/* security parameters; the AP itself is cfg80211's choice */
		memset(&st.wpa, 0, sizeof(st.wpa));
		if (a->enc != ENC_NONE) {
			int mfp = st.bss.mfpc;			/* MFP when the AP offers it */

			memcpy(st.wpa.pmk, a->pmk, 32);
			memcpy(st.wpa.spa, st.mac, 6);
			st.wpa.akm = st.bss.akm;
			st.wpa.mfp = mfp;
			st.wpa.ie_len = wpa_rsn_ie(st.wpa.ie, st.bss.akm, mfp, 0);
		}
		say("wifi: connecting to \"%s\" (%s%s)%s\n", show ? a->ssid : "*",
		       a->enc == ENC_NONE ? "open" : "WPA2-PSK/CCMP", st.wpa.mfp ? ", MFP" : "", st.roam_to ? ", roaming" : "");
		if (nl_connect(&st.nl, st.ifindex, a->ssid, st.roam_to ? st.bss.bssid : NULL, st.bss.freq,
			       st.wpa.ie, st.wpa.ie_len, st.wpa.akm, st.wpa.mfp)) {
			say("wifi: connect request failed\n");
			continue;
		}
		go(S_CONNECT, 15);
		return;
	}
	say("wifi: no saved network in range\n");
	go(S_WAIT, 10);
}

#endif

static void wifi_keys(const struct wpa_keys *k, int done)
{
	if ((done & WPA_PTK) && nl_new_key(&st.nl, st.ifindex, 0, WPA_CIPHER_CCMP, k->tk, 16, NULL, 0, st.bss.bssid))
		say("wifi: pairwise key install failed\n");
	if ((done & WPA_GTK) && k->gtk_len == 16 &&
	    nl_new_key(&st.nl, st.ifindex, k->gtk_idx, WPA_CIPHER_CCMP, k->gtk, 16, k->gtk_rsc, 6, NULL))
		say("wifi: group key install failed\n");
	if ((done & WPA_GTK) && k->have_igtk && st.wpa.mfp &&
	    nl_new_key(&st.nl, st.ifindex, k->igtk_idx, WPA_CIPHER_BIP, k->igtk, 16, k->ipn, 6, NULL))
		say("wifi: IGTK install failed\n");
}

/* connected: link quality monitor (CQM: RSSI threshold, beacon loss) */
static void wifi_up(void)
{
	st.roam = 0;
#ifdef WPA_EXT_AKM
	ext_link_up();
#endif
	if (nl_set_cqm(&st.nl, st.ifindex, CQM_THOLD, CQM_HYST))
		say("wifi: CQM not available\n");
	go(S_UP, 0);
	addr_up();
}

/* a roaming candidate of the current network: same or stronger security than the link (an SAE / OWE link
 * does not move to a WPA2-PSK / open AP; an OWE link may move to another OWE AP) */
static int roam_ok(const struct bss *b)
{
#ifdef WPA_EXT_AKM
	int akm = bss_akm(st.cur, &st.c.ap[st.cur], b);

	return akm >= 0 && ext_rank(akm) >= ext_rank(st.wpa.akm);
#else
	return st.c.ap[st.cur].enc == ENC_NONE ? !b->privacy : b->rsn_ok;
#endif
}

/* a roaming scan finished: move to a clearly better AP of the same network */
static void wifi_roam(void)
{
	struct bss *list = scan_list;
	struct sta s;
	int n = nl_get_scan(&st.nl, st.ifindex, list, 64), j, best = -1, cur;

	st.roam = 0;
	cur = nl_get_station(&st.nl, st.ifindex, st.bss.bssid, &s) ? st.bss.signal_mbm / 100 : s.signal_avg;
	for (j = 0; j < n; j++)
		if (!strcmp(list[j].ssid, st.bss.ssid) && memcmp(list[j].bssid, st.bss.bssid, 6) && roam_ok(&list[j]) &&
		    list[j].signal_mbm / 100 >= cur + ROAM_GAIN && (best < 0 || list[j].signal_mbm > list[best].signal_mbm))
			best = j;
	if (best < 0) {
		say("wifi: roaming scan: no better AP (current %d dBm)\n", cur);
		return;
	}
	event("wifi: roaming to a better AP%s", "");
	say("wifi: %d dBm -> %d dBm\n", cur, list[best].signal_mbm / 100);
	addr_down();
	nl_disconnect(&st.nl, st.ifindex);
	st.bss = list[best];
	st.roam_to = 1;			/* the next pick connects to this AP */
	go(S_WAIT, 1);
}

static void eapol_rx(void)
{
	uint8_t f[2048], out[512];
	struct wpa_keys k;
	struct sockaddr_ll from;
	socklen_t fl = sizeof(from);
	int n = (int)recvfrom(st.eapol, f, sizeof(f), MSG_DONTWAIT, (struct sockaddr *)&from, &fl), r, done, was_up;

	/* only while associated, and only from the AP we associated with (the CONNECT event set
	 * st.bss.bssid): a frame with another source address is somebody else's */
	if (n <= 0 || st.state < S_HANDSHAKE || st.state > S_UP || memcmp(from.sll_addr, st.bss.bssid, 6))
		return;
	was_up = st.state == S_UP;
	memset(&k, 0, sizeof(k));
	r = wpa_rx(&st.wpa, f, (size_t)n, out, sizeof(out), &k, &done, urandom);
#ifdef WPA_EXT_AKM
	if (r == WPA_RSN_MISMATCH) {
		/* the AP's real RSN IE (in M3) is not the one of the beacon we chose the AKM by */
		say("wifi: RSN IE of M3 differs from the beacon (forged beacon?), disconnecting\n");
		st.no_ext &= ~(1u << st.cur);	/* SAE / OWE again if the beacon hid them */
		ext_fail(EXT_NOCOUNT);
		addr_down();
		nl_disconnect(&st.nl, st.ifindex);
		go(S_WAIT, 3);
		return;
	}
#endif
	if (r > 0)
		eapol_send(out, r);			/* M2 / M4 / group 2/2 */
	if (!done)
		return;
	wifi_keys(&k, done);
	if (done & WPA_PTK) {
#ifdef WPA_EXT_AKM
		if (k.td & 0x09)		/* Transition Disable: WPA3-Personal / OWE only from now on */
			ext_good();
#endif
		nl_authorize(&st.nl, st.ifindex, st.bss.bssid);
		event("wifi: WPA2 handshake done%s", k.have_igtk && st.wpa.mfp ? " (IGTK)" : "");
		if (!was_up)			/* a PTK rekey of a running link keeps its address */
			wifi_up();
	} else {
		say("wifi: group key renewed (idx %d)\n", k.gtk_idx);
	}
}

static void scan_reply(void);

static void nl_rx(void)
{
	int status, ev = nl_event(&st.nl, &status);

	switch (ev) {
	case NL_EV_SCAN_DONE:
	case NL_EV_SCAN_ABORTED:
		if (st.state == S_SCAN)
			wifi_pick();
		else if (st.state == S_UP && st.roam)
			wifi_roam();
		if (st.scan_until)		/* a "scan" is waiting (after the pick: no new scan during a connect) */
			scan_reply();
		break;
	case NL_EV_CQM_LOW:
		if (st.state == S_UP && !st.roam) {
			event("wifi: weak signal, looking for a better AP%s", "");
			const char *ss[1] = { st.bss.ssid };
			st.roam = !nl_trigger_scan(&st.nl, st.ifindex, ss, 1);
		}
		break;
	case NL_EV_CQM_HIGH:
		st.status_at = 0;
		break;
	case NL_EV_CONNECT:
		if (st.state != S_CONNECT)
			break;
		st.roam_to = 0;
		if (status) {
			say("wifi: association failed (status %d)\n", status);
#ifdef WPA_EXT_AKM
			ext_fail(EXT_COUNT);
#endif
			go(S_WAIT, 5);
			break;
		}
#ifdef WPA_EXT_AKM
		if (st.wpa.akm)
			ap_rsn();
#endif
		memcpy(st.bss.bssid, st.nl.bssid, 6);		/* the AP cfg80211 associated with */
		memcpy(st.wpa.aa, st.nl.bssid, 6);
#ifdef NETWORKD_OWE
		if (st.wpa.akm == WPA_AKM_OWE) {
			uint8_t peer[EC_POINT];
			int bad = owe_find(st.nl.owe_dh, st.nl.owe_dh_len, peer) ||
				  owe_pmk(st.owe_priv, st.owe_pub, peer, st.wpa.pmk);

			explicit_bzero(st.owe_priv, sizeof(st.owe_priv));
			if (bad) {
				say("wifi: OWE: no usable DH element from the AP\n");
				ext_fail(EXT_COUNT);
				nl_disconnect(&st.nl, st.ifindex);
				go(S_WAIT, 3);
				break;
			}
			go(S_HANDSHAKE, 10);		/* M1 comes from the AP */
			break;
		}
#endif
		if (st.c.ap[st.cur].enc == ENC_NONE) {
			event("wifi: associated (open)%s", "");
			wifi_up();
		} else {
			go(S_HANDSHAKE, 10);		/* M1 comes from the AP */
		}
		break;
#ifdef NETWORKD_WPA3
	case NL_EV_AUTH:			/* SAE: the AP's answer to our commit / confirm */
		if (st.state == S_CONNECT && st.ext && st.wpa.akm == WPA_AKM_SAE)
			sae_rx();
		break;
	case NL_EV_ASSOC:			/* SAE (no SME): cfg80211 follows with a CONNECT event, which carries on;
					 * only a timeout (no response frame) has no CONNECT event */
		if (st.state != S_CONNECT || !st.ext || st.wpa.akm != WPA_AKM_SAE || status >= 0)
			break;
		say("wifi: association timed out\n");
		sae_abort(EXT_COUNT);
		break;
#endif
	case NL_EV_DISCONNECT:
		if (st.state >= S_CONNECT && st.state <= S_UP) {
			say("wifi: disconnected (reason %d), reconnecting\n", status);
#ifdef WPA_EXT_AKM
			if (st.state < S_UP)
				ext_fail(EXT_NOCOUNT);	/* deauth / disassociation: not authenticated */
#endif
			addr_down();
			go(S_WAIT, 3);
		}
		break;
	}
}

/* ---- main loop ---- */
/* the log lives in RAM (initramfs): when stdout is a regular file, start over at 32 KB */
static void log_cap(void)
{
	struct stat s;

	if (!fstat(1, &s) && S_ISREG(s.st_mode) && s.st_size > 32768 && !ftruncate(1, 0))
		lseek(1, 0, SEEK_SET);
}

static void tick(void)
{
	time_t t = mono();

	log_cap();
	if (!st.status_at || t - st.status_at >= 5)
		status_write();

	if (!st.ifn || st.held)			/* "disconnect": no address, no Wi-Fi attempts */
		return;
	if (st.dhcp_on)
		dhcp_event(dhcp_tick(&st.dhcp));
	if (!st.wifi) {				/* cable: follow the carrier */
		int c = nc_carrier(st.ifn);

		if (st.state == S_LINK && c) {
			say("eth: link up\n");
			go(S_UP, 0);
			addr_up();
		} else if (st.state == S_UP && !c) {
			say("eth: link down\n");
			addr_down();
			go(S_LINK, 0);
		}
		return;
	}
	if (t < st.deadline)
		return;
	switch (st.state) {
	case S_SCAN:				/* no scan event: try the results anyway */
		wifi_pick();
		break;
	case S_CONNECT:
	case S_HANDSHAKE:
		say("wifi: %s timed out\n", sname[st.state]);
#ifdef WPA_EXT_AKM
		ext_fail(EXT_COUNT);
#endif
#ifdef NETWORKD_WPA3
		if (st.state == S_CONNECT && st.wpa.akm == WPA_AKM_SAE)
			nl_deauth(&st.nl, st.ifindex, st.bss.bssid);	/* an authentication may still be pending */
#endif
		nl_disconnect(&st.nl, st.ifindex);
		go(S_WAIT, 3);
		break;
	case S_WAIT:
		wifi_scan();
		break;
	}
}

/* ---- interfaces (hot-plug) ---- */
static void nl_drain(void)		/* nl80211 events queued while Wi-Fi was not in use */
{
	struct pollfd p = { st.nl.ev, POLLIN, 0 };
	int s;

	while (poll(&p, 1, 0) > 0 && (p.revents & POLLIN))
		nl_event(&st.nl, &s);
}

/* eth0 with a carrier, else wlan0, else eth0 (waits for a cable); -i: only that one */
static const char *pick_if(void)
{
	int eth = nc_index("eth0") != 0;

	if (st.force)
		return nc_index(st.force) ? st.force : NULL;
	if (eth && nc_carrier("eth0"))
		return "eth0";
	if (nc_index("wlan0"))
		return "wlan0";
	return eth ? "eth0" : NULL;
}

static void detach(void)
{
	say("interface: %s released\n", st.ifn);
	addr_down();
	if (st.wifi) {
		if (st.state >= S_CONNECT && st.state <= S_UP && nc_index(st.ifn) == st.ifindex)
			nl_disconnect(&st.nl, st.ifindex);
		if (st.eapol >= 0)
			close(st.eapol);
		st.eapol = -1;
	}
	st.ifn = NULL;
	st.ifindex = st.wifi = st.roam = st.roam_to = 0;
	go(S_NONE, 0);
}

static int attach(const char *ifn)
{
	st.ifn = ifn;
	st.ifindex = nc_index(ifn);
	st.wifi = !strncmp(ifn, "wlan", 4);
	nc_up(ifn);
	nc_hwaddr(ifn, st.mac);
	event("interface: %s", ifn);
	if (!st.wifi) {
		if (!st.force && !nc_carrier(ifn))
			say("%s: no cable; waiting for a cable or wlan0\n", ifn);
		go(S_LINK, 0);
		return 0;
	}
	if (!st.nl_ok && nl_open(&st.nl)) {
		warn("networkd: nl80211: %s\n", strerror(errno));
		if (st.nl.fd > 0)
			close(st.nl.fd);
		if (st.nl.ev > 0)
			close(st.nl.ev);
		st.ifn = NULL;
		return -1;
	}
	st.nl_ok = 1;
	if (!st.pmk_ok) {			/* PBKDF2, 4096 x HMAC-SHA1 each: only when Wi-Fi is used */
		int i;

		for (i = 0; i < st.c.n_ap; i++)
			if (st.c.ap[i].enc != ENC_NONE && supported(st.c.ap[i].enc))
				wpa_pmk(st.c.ap[i].key, (const uint8_t *)st.c.ap[i].ssid, strlen(st.c.ap[i].ssid),
					st.c.ap[i].pmk);
		st.pmk_ok = 1;
	}
	/* an earlier networkd may have left the interface associated (cfg80211 keeps the link when we die): the new
	 * CONNECT would fail with EALREADY and the old keys/address belong to a handshake nobody tracks - start clean */
	addr_down();
	nl_disconnect(&st.nl, st.ifindex);
	usleep(300000);
	nl_drain();
	if ((st.eapol = eapol_open()) < 0) {
		warn("networkd: EAPOL socket: %s\n", strerror(errno));
		st.ifn = NULL;
		return -1;
	}
	if (st.held)
		go(S_WAIT, 0);
	else
		wifi_scan();
	return 0;
}

/* every loop pass (woken early by rtnetlink link events): follow what is plugged in */
static void hotplug(void)
{
	const char *want;

	if (nc_index("eth0"))
		nc_up("eth0");			/* a down interface reports no carrier */
	if (mono() < st.retry_at)
		return;
	want = pick_if();
	if (st.ifn && (!want || strcmp(want, st.ifn) || nc_index(st.ifn) != st.ifindex))
		detach();			/* gone, re-plugged, or a better one is there */
	if (!st.ifn && want && attach(want)) {
		st.retry_at = mono() + 10;
		go(S_NONE, 0);
	}
}

/* ---- control socket (ctl.c, protocol in proto.h) ---- */
static const char *pub_state(void)
{
	uint32_t ip;

	if (st.held)
		return "off";
	if (!st.ifn)
		return "down";
	switch (st.state) {
	case S_SCAN:
		return "scanning";
	case S_CONNECT:
	case S_HANDSHAKE:
		return "connecting";
	case S_UP:
		return addr_cur(NULL, &ip) ? "up" : "dhcp";
	}
	return "down";
}

static const char *sec_name(uint32_t e) { return e == ENC_NONE ? "open" : supported(e) ? "wpa2-psk" : enc_name(e); }

/* the security a BSS offers (scan): open, owe, wpa2-psk, wpa3-sae, wpa3-transition (SAE and WPA2-PSK), other */
static const char *bss_sec(const struct bss *b)
{
#ifdef WPA_EXT_AKM
	if (b->rsn_ok && (b->akms & 1u << WPA_AKM_OWE))
		return "owe";
	if (!b->privacy)
		return "open";
	if (b->rsn_ok && (b->akms & 1u << WPA_AKM_SAE))
		return b->akm ? "wpa3-transition" : "wpa3-sae";
	return b->rsn_ok && b->akm ? "wpa2-psk" : "other";
#else
	/* not usable in this build, but recognised: the suites of the RSN IE tell what the network is */
	if (b->suites & 1u << 18)
		return "owe";
	if (!b->privacy)
		return "open";
	if (b->suites & 1u << 8)
		return b->suites & (1u << 2 | 1u << 6) ? "wpa3-transition" : "wpa3-sae";
	return b->rsn_ok ? "wpa2-psk" : "other";
#endif
}

static int chan(uint32_t f) { return f == 2484 ? 14 : f < 5000 ? ((int)f - 2407) / 5 : ((int)f - 5000) / 5; }

/* the next space-separated word of *p (NUL terminated in place); *p: the rest, leading spaces skipped */
static char *word(char **p)
{
	char *w = *p, *e;

	while (*w == ' ')
		w++;
	for (e = w; *e && *e != ' '; e++)
		;
	if (*e)
		*e++ = 0;
	while (*e == ' ')
		e++;
	*p = e;
	return w;
}

/* dotted quad -> network byte order */
static int ip4(const char *s, uint32_t *out)
{
	uint8_t b[4];
	int i;

	for (i = 0; i < 4; i++, s++) {
		unsigned int v = 0, d = 0;

		while (*s >= '0' && *s <= '9' && d < 3) {
			v = v * 10 + (unsigned int)(*s++ - '0');
			d++;
		}
		if (!d || v > 255 || *s != (i < 3 ? '.' : 0))
			return -1;
		b[i] = (uint8_t)v;
	}
	memcpy(out, b, 4);
	return 0;
}

/* drop the link and start over (or stay off: st.held) */
static void restart(void)
{
	if (!st.ifn)
		return;
	addr_down();
	if (!st.wifi) {
		go(S_LINK, 0);			/* tick() brings it up again on a carrier */
		return;
	}
	if (st.state >= S_CONNECT && st.state <= S_UP)
		nl_disconnect(&st.nl, st.ifindex);
	st.roam = st.roam_to = 0;
	go(S_WAIT, 0);				/* tick(): a scan now */
}

/* the address settings changed: apply them now when the link is up */
static void readdr(void)
{
	if (st.ifn && st.state == S_UP) {
		addr_down();
		addr_up();
	}
}

static void cmd_status(struct ctl_client *k)
{
	char a[5][16], q[4 * 32 + 3];
	uint32_t ip;
	int e = nc_index("eth0") ? nc_carrier("eth0") : -1;

	ctl_line(k, "iface=%s", st.ifn ? st.ifn : "none");
	ctl_line(k, "state=%s", pub_state());
	ctl_line(k, "mode=%s", st.c.dhcp ? "dhcp" : "static");
	ctl_line(k, "eth0=%s", e < 0 ? "none" : e ? "up" : "down");
	if (st.pref >= 0)
		ctl_line(k, "prefer=%d", st.pref + 1);
	if (st.wifi && st.state >= S_CONNECT && st.state <= S_UP) {
		const uint8_t *b = st.bss.bssid;
		struct sta s;

		ctl_quote(q, st.bss.ssid);
		ctl_line(k, "ssid=%s", q);
		ctl_line(k, "bssid=%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]);
		ctl_line(k, "chan=%d", chan(st.bss.freq));
		ctl_line(k, "freq=%u", st.bss.freq);
#ifdef WPA_EXT_AKM
		ctl_line(k, "security=%s", st.wpa.akm == WPA_AKM_SAE ? "wpa3-sae" : st.wpa.akm == WPA_AKM_OWE ? "owe" :
			 sec_name(st.c.ap[st.cur].enc));
#else
		ctl_line(k, "security=%s", sec_name(st.c.ap[st.cur].enc));
#endif
		ctl_line(k, "mfp=%d", st.wpa.mfp ? 1 : 0);	/* management frame protection in use */
		if (st.state == S_UP && !nl_get_station(&st.nl, st.ifindex, st.bss.bssid, &s))
			ctl_line(k, "rssi=%d", s.signal);
	}
	if (addr_cur(a, &ip)) {
		ctl_line(k, "ip=%s", a[0]);
		ctl_line(k, "mask=%s", a[1]);
		ctl_line(k, "gw=%s", a[2]);
		ctl_line(k, "dns=%s,%s", a[3], a[4]);
		if (st.c.dhcp)
			ctl_line(k, "lease_left=%d", (int)(st.dhcp.bound_at + (time_t)st.dhcp.lease - mono()));
	} else {
		ctl_line(k, "ip=none");
	}
	ctl_end(k, "ok status");
}

static void scan_lines(struct ctl_client *k, int n)
{
	char q[4 * 32 + 3];
	int i, j;

	for (i = 0; i < n; i++) {
		const struct bss *b = &scan_list[i];
		int saved = 0;

		for (j = 0; j < st.c.n_ap && b->ssid[0]; j++)
			if (!strcmp(st.c.ap[j].ssid, b->ssid)) {
				saved = j + 1;
				break;
			}
		ctl_quote(q, b->ssid);
		ctl_line(k, "bssid=%02x:%02x:%02x:%02x:%02x:%02x chan=%d freq=%u rssi=%d sec=%s saved=%d ssid=%s",
			 b->bssid[0], b->bssid[1], b->bssid[2], b->bssid[3], b->bssid[4], b->bssid[5], chan(b->freq),
			 b->freq, b->signal_mbm / 100, bss_sec(b), saved, q);
	}
}

/* the scan finished (or timed out, or Wi-Fi is gone): answer every client waiting for it */
static void scan_reply(void)
{
	int on = st.ifn && st.wifi, n = on ? nl_get_scan(&st.nl, st.ifindex, scan_list, 64) : -1, i, waiting = 0;

	st.scan_until = 0;
	for (i = 0; i < CTL_MAX; i++)		/* the set first: a resumed client may ask for a new scan */
		if (ctl_cl[i].fd >= 0 && ctl_cl[i].wait)
			waiting |= 1 << i;
	for (i = 0; i < CTL_MAX; i++) {
		struct ctl_client *k = &ctl_cl[i];

		if (!(waiting & 1 << i))
			continue;
		if (n < 0) {
			ctl_end(k, "err scan: %s", on ? "no results" : "wlan0 no longer in use");
		} else {
			scan_lines(k, n);
			ctl_end(k, "ok scan %d", n);
		}
		if (k->fd >= 0)
			ctl_resume(k);
	}
}

static void cmd_scan(struct ctl_client *k)
{
	const char *ss[MAX_AP];
	int n, i, cached = st.state == S_CONNECT || st.state == S_HANDSHAKE;	/* do not disturb a connect */

	if (!st.ifn || !st.wifi) {
		ctl_end(k, "err scan: wlan0 not in use");
		return;
	}
	if (!cached && st.state != S_SCAN && !st.roam && !st.scan_until) {	/* else a scan is running already */
		for (i = n = 0; i < st.c.n_ap; i++)
			if (supported(st.c.ap[i].enc))
				ss[n++] = st.c.ap[i].ssid;
		cached = nl_trigger_scan(&st.nl, st.ifindex, ss, n) != 0;
	}
	if (cached) {
		n = nl_get_scan(&st.nl, st.ifindex, scan_list, 64);
		if (n < 0) {
			ctl_end(k, "err scan: no results");
			return;
		}
		scan_lines(k, n);
		ctl_end(k, "ok scan %d (cached)", n);
		return;
	}
	k->wait = 1;				/* answered by scan_reply() */
	if (!st.scan_until)
		st.scan_until = mono() + 15;
}

static void cmd_connect(struct ctl_client *k, const char *arg)
{
	long v = parse_num(arg);
	int i = -1;

	if (!st.ifn || !st.wifi) {
		ctl_end(k, "err connect: wlan0 not in use");
		return;
	}
	if (*arg) {
		if (v >= 1 && v <= st.c.n_ap)
			i = (int)v - 1;
		for (int j = 0; i < 0 && j < st.c.n_ap; j++)
			if (!strcmp(st.c.ap[j].ssid, arg))
				i = j;
		if (i < 0) {
			ctl_end(k, "err connect: no such saved network (see list)");
			return;
		}
		if (!supported(st.c.ap[i].enc)) {
			ctl_end(k, "err connect: network %d: %s not supported", i + 1, enc_name(st.c.ap[i].enc));
			return;
		}
	}
	say("control: connect\n");
	st.pref = i;
	st.held = 0;
	restart();
	if (i < 0)
		ctl_end(k, "ok connect any");
	else
		ctl_end(k, "ok connect %d", i + 1);
}

/* "join SSID PASSPHRASE": a WPA2 / WPA3 network for this run only (RAM: nothing is stored, the passphrase is never printed).
 * It takes a free saved slot or replaces the last one (a restart of networkd brings the stored ones back) and connects to
 * it; SAE is used when the AP offers it (bss_akm).  The passphrase is the last word: an SSID may hold spaces, it may not. */
static void cmd_join(struct ctl_client *k, char *arg)
{
	char *pass = strrchr(arg, ' ');
	struct ap *a;
	int i;

	if (!st.ifn || !st.wifi) {
		ctl_end(k, "err join: wlan0 not in use");
		return;
	}
	if (!pass || pass == arg) {
		ctl_end(k, "err join: usage: join SSID PASSPHRASE (the passphrase is the last word, 8..63 characters)");
		return;
	}
	*pass++ = 0;
	if (strlen(arg) < 1 || strlen(arg) > 32 || strlen(pass) < 8 || strlen(pass) > 63) {
		ctl_end(k, "err join: SSID 1..32 characters, passphrase 8..63");
		return;
	}
	i = st.c.n_ap < MAX_AP ? st.c.n_ap++ : MAX_AP - 1;
	a = &st.c.ap[i];
	memset(a, 0, sizeof(*a));
	memcpy(a->ssid, arg, strlen(arg));		/* (the lengths are checked above; a was cleared) */
	memcpy(a->key, pass, strlen(pass));
	a->enc = ENC_WPA2_MIXED;
	wpa_pmk(a->key, (const uint8_t *)a->ssid, strlen(a->ssid), a->pmk);	/* (the PBKDF2: about a second) */
#ifdef WPA_EXT_AKM
	st.no_ext &= ~(1u << i);
	st.ext_ok &= ~(1u << i);
	st.ext_fails[i] = 0;
#endif
	say("control: join network %d (RAM only)\n", i + 1);
	st.pref = i;
	st.held = 0;
	restart();
	ctl_end(k, "ok join %d", i + 1);
}

static void cmd_static(struct ctl_client *k, char *arg)
{
	uint32_t v[5] = { 0, 0, 0, 0, 0 }, m;
	int n;

	for (n = 0; *arg && n < 5; n++)
		if (ip4(word(&arg), &v[n]))
			break;
	m = ntohl(v[1]);
	if (*arg || n < 4 || !v[0] || !m || (~m & (~m + 1))) {
		ctl_end(k, "err static: usage: static IP MASK GW DNS [DNS2]");
		return;
	}
	say("control: static address\n");
	st.c.dhcp = 0;
	st.c.ip = v[0];
	st.c.mask = v[1];
	st.c.gw = v[2];
	st.c.dns[0] = v[3];
	st.c.dns[1] = v[4];
	readdr();
	ctl_end(k, "ok static");
}

void ctl_command(struct ctl_client *k, char *line)
{
	char *arg = line, *w = word(&arg), q[4 * 32 + 3];
	int i;

	if (*arg && (!strcmp(w, "status") || !strcmp(w, "scan") || !strcmp(w, "list") || !strcmp(w, "reconnect") ||
		     !strcmp(w, "disconnect") || !strcmp(w, "dhcp") || !strcmp(w, "help"))) {
		ctl_end(k, "err %s: no arguments", w);
	} else if (!strcmp(w, "status")) {
		cmd_status(k);
	} else if (!strcmp(w, "scan")) {
		cmd_scan(k);
	} else if (!strcmp(w, "list")) {
		for (i = 0; i < st.c.n_ap; i++) {
			ctl_quote(q, st.c.ap[i].ssid);
			ctl_line(k, "index=%d sec=%s usable=%d%s ssid=%s", i + 1, sec_name(st.c.ap[i].enc),
				 supported(st.c.ap[i].enc), st.wifi && st.state >= S_CONNECT && st.state <= S_UP &&
				 st.cur == i ? " current=1" : "", q);
		}
		ctl_end(k, "ok list %d", st.c.n_ap);
	} else if (!strcmp(w, "connect")) {
		cmd_connect(k, arg);
	} else if (!strcmp(w, "join")) {
		cmd_join(k, arg);
	} else if (!strcmp(w, "reconnect") || !strcmp(w, "disconnect")) {
		say("control: %s\n", w);
		st.held = w[0] == 'd';
		if (!st.held)
			st.pref = -1;
		restart();
		ctl_end(k, "ok %s", w);
	} else if (!strcmp(w, "dhcp")) {
		say("control: dhcp\n");
		st.c.dhcp = 1;
		readdr();
		ctl_end(k, "ok dhcp");
	} else if (!strcmp(w, "static")) {
		cmd_static(k, arg);
	} else if (!strcmp(w, "iface")) {
		if (!strcmp(arg, "auto"))
			st.force = NULL;
		else if (!strcmp(arg, "eth0"))
			st.force = "eth0";
		else if (!strcmp(arg, "wlan0"))
			st.force = "wlan0";
		else {
			ctl_end(k, "err iface: auto, eth0 or wlan0");
			return;
		}
		say("control: iface %s\n", st.force ? st.force : "auto");
		st.retry_at = 0;		/* hotplug() switches in this loop pass */
		ctl_end(k, "ok iface %s", st.force ? st.force : "auto");
	} else if (!strcmp(w, "events") && (!*arg || !strcmp(arg, "on") || !strcmp(arg, "off"))) {
		k->events = strcmp(arg, "off") != 0;
		ctl_end(k, k->events ? "ok stream events" : "ok events off");
	} else if (!strcmp(w, "help")) {
		ctl_end(k, "ok status scan list connect [N|SSID] join SSID PASSPHRASE reconnect disconnect dhcp static IP MASK GW DNS [DNS2] "
			"iface auto|eth0|wlan0 events [on|off]");
	} else {
		ctl_end(k, "err unknown command: %s (see help)", w);
	}
}

/* every loop pass: what changed since the last pass, as events (proto.h) */
static void publish(void)
{
	static const char *ifn = "?", *state;
	static char ssid[33];
	static int link = -1, wup;
	static uint32_t ip = 1;
	const char *s = pub_state();
	int l = st.ifn && st.state == S_UP, w = l && st.wifi;
	uint32_t a;
	char t[4 * 32 + 3];

	addr_cur(NULL, &a);
	if (ifn != st.ifn) {
		ifn = st.ifn;
		ctl_event("iface %s", ifn ? ifn : "none");
	}
	if (l != link) {
		link = l;
		ctl_event("link %s", l ? "up" : "down");
	}
	if (w != wup || (w && strcmp(ssid, st.bss.ssid))) {
		wup = w;
		memcpy(ssid, st.bss.ssid, sizeof(ssid));
		ctl_quote(t, ssid);
		if (w)
			ctl_event("wifi connected %s", t);
		else
			ctl_event("wifi disconnected");
	}
	if (a != ip) {
		ip = a;
		nc_ipstr(a, t);
		ctl_event("ip %s", a ? t : "none");
	}
	if (s != state) {
		state = s;
		ctl_event("state %s", s);
	}
}

int main(int argc, char **argv)
{
	const char *file = "/dev/mtd7";
	long off = 0xF0000;
	int print_only = 0, i, rtnl;

#ifdef NETWORKD_TEST
	for (i = 1; i < argc; i++) {		/* -f FILE -o OFFSET -i IF -p -s (separate words) */
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;

		if (!strcmp(a, "-p"))
			print_only = 1;
		else if (!strcmp(a, "-s"))
			show = 1;
		else if (!strcmp(a, "-f") && v)
			file = argv[++i];
		else if (!strcmp(a, "-i") && v)
			st.force = argv[++i];
		else if (!strcmp(a, "-o") && v && (off = parse_num(v)) >= 0)
			i++;
		else {
			warn("usage: networkd [-f FILE] [-o OFFSET] [-i IF] [-p] [-s]\n");
			return 2;
		}
	}
#else
	(void)argv;
	if (argc > 1) {
		warn("usage: networkd (no arguments)\n");
		return 2;
	}
#endif
	signal(SIGPIPE, SIG_IGN);
	if (load(file, off, &st.c))
		return 1;
	print_cfg(&st.c);
	if (print_only)
		return 0;
	st.eapol = -1;
	st.nl.fd = st.nl.ev = -1;
	st.pref = st.ctl = -1;
	if ((rtnl = nc_link_open()) < 0)
		warn("networkd: rtnetlink: %s (polling only)\n", strerror(errno));
	st.state = S_NONE;
	hotplug();
	if (!st.ifn)
		say("waiting for %s\n", st.force ? st.force : "eth0 or wlan0");
	for (;;) {
		struct pollfd p[5 + CTL_MAX];
		int n = 0, to = 1000, nfix, acc = 0;

		if (st.ctl < 0 && mono() >= st.ctl_retry) {	/* not fatal: the network comes up without it */
			if ((st.ctl = ctl_open(NETD_SOCK)) < 0) {
				warn("networkd: control socket %s: %s (retry in 10 s)\n", NETD_SOCK, strerror(errno));
				st.ctl_retry = mono() + 10;
			} else {
				say("control: %s\n", NETD_SOCK);
			}
		}
		if (st.ctl >= 0) {
			p[n].fd = st.ctl; p[n++].events = POLLIN;
		}
		if (rtnl >= 0) {
			p[n].fd = rtnl; p[n++].events = POLLIN;
		}
		if (st.wifi && st.eapol >= 0) {
			p[n].fd = st.nl.ev; p[n++].events = POLLIN;
			p[n].fd = st.eapol; p[n++].events = POLLIN;
		}
		if (st.dhcp_on) {
			p[n].fd = st.dhcp.fd; p[n++].events = POLLIN;
			if (dhcp_timeout_ms(&st.dhcp) < to)
				to = dhcp_timeout_ms(&st.dhcp);
		}
		nfix = n;
		n += ctl_pollfds(p + n);
		if (poll(p, (nfds_t)n, to) < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		for (i = 0; i < nfix; i++) {	/* first: a command below may close and reopen these fds */
			if (!(p[i].revents & POLLIN))
				continue;
			if (p[i].fd == st.ctl)
				acc = 1;
			else if (p[i].fd == rtnl)
				nc_link_drain(rtnl);
			else if (st.wifi && p[i].fd == st.nl.ev)
				nl_rx();
			else if (st.wifi && p[i].fd == st.eapol)
				eapol_rx();
			else if (st.dhcp_on && p[i].fd == st.dhcp.fd)
				dhcp_event(dhcp_rx(&st.dhcp));
		}
		ctl_input(p + nfix, n - nfix);
		if (acc)			/* after the clients: a slot freed in this pass is not reused in it */
			ctl_accept(st.ctl);
		if (st.scan_until && (!st.ifn || !st.wifi || mono() >= st.scan_until))
			scan_reply();
		hotplug();
		if (st.ifn)
			tick();
		else if (!st.status_at || mono() - st.status_at >= 5)
			status_write();
		publish();
	}
}
