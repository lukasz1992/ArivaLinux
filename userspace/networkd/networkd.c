/*
 * networkd - network manager for the Ferguson Ariva 54 (ALi C3503D) Linux port.  One process,
 * no busybox.  Settings: /etc/networkd.conf (conf_save writes it, 0600: it holds the Wi-Fi keys).  At the first start
 * (no such file) they are imported, once, from the receiver's own settings (SYSTEM_DATA record in the last 64 KiB of
 * the "userdb" partition, docs/research/a54_settings.md: address, STB name, up to 3 saved Wi-Fi networks) and written
 * there; from then on only the file counts (up to MAX_AP networks, in their order).  It brings the network up:
 *   - interface: eth0 with a cable, else Wi-Fi (wlanN), else eth0 without a cable; both are watched all the
 *     time (rtnetlink link events + a 1 s check): eth0 is there from boot or never, wlan0 (USB) comes
 *     and goes. Switch over when wlan0 appears/disappears or the cable is (un)plugged; never exits;
 *   - Wi-Fi (nl80211, cfg80211 SME): scan, first saved network in range, Open or WPA2-PSK/CCMP
 *     (optional MFP), own supplicant (wpa.c), GTK rekey, reconnect after a disconnect;
 *   - address: own DHCP client (dhcp.c) or the static settings; ioctl (netcfg.c), resolv.conf.
 * WEP, TKIP and WPA1 are not supported (such saved networks are skipped).
 *   - control: the UNIX socket /run/networkd.sock (../common/ctl.c, protocol in proto.h) in the same
 *     poll() loop, no threads: status, scan, saved networks, connect/disconnect, DHCP/static, interface
 *     choice, adding and forgetting networks, reload, events.  Changes are written to networkd.conf (only when the
 *     text changes; the flash settings are never written).  The snapshot file /run/networkd.status stays as it was.
 *
 * networkd [-c CONF] [-S SOCKET] [-n] [-f FILE] [-o OFFSET] [-i IF] [-p] [-s]
 *   -c     the settings file (default /etc/networkd.conf)
 *   -f/-o  the import source when CONF is missing (default /dev/mtd7 @0xF0000; a whole .abs: -o 0x7F0000)
 *   -S     the control socket (default NETD_SOCK; a second instance for another adapter)
 *   -n     associate only: no address, route, DNS or DHCP (with -i/-S: test a second adapter next to the first)
 *   -i     force the interface (waits for it)   -p  print the settings and exit   -s  show secrets when printing
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>			/* rename(), snprintf, the configuration file: output goes through out.c */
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
#include "owe.h"
#include "wpa3.h"

#define SECTOR		0x10000
#define REC_START	0x12345678u
#define REC_END		0x87654321u
#define FW_MAX_AP	3			/* the original firmware's list */
#define MAX_AP		8			/* saved networks in networkd.conf */
#define CONF_FILE	"/etc/networkd.conf"
#define ENC_NONE	0
#define ENC_WPA2_AES	6
#define ENC_WPA2_MIXED	8			/* WPA2PSK_TKIPAES: we use CCMP */

struct ap {
	char ssid[33];
	uint32_t enc;				/* ENC_NONE (no key) or ENC_WPA2_AES (a key): the method is chosen per AP when connecting */
	char key[137];
	uint8_t pmk[32];
	uint8_t strong;				/* SAE / OWE worked here once, or its AP sent a Transition Disable KDE: never
						 * WPA2-PSK / open again (wpa3N= in networkd.conf; "add" clears it) */
};
struct cfg {
	unsigned n;				/* imported: the flash record size; 0 from networkd.conf */
	char iface[8];				/* "": auto; "eth0" or "wlanN": only that one */
	int prefer;				/* auto: 0 keep the working interface, 1 eth0 when it has a cable, 2 Wi-Fi */
	int use_last, dhcp;
	uint32_t ip, mask, gw, dns[2];		/* network byte order */
	char name[33];
	int n_ap;
	struct ap ap[MAX_AP];
	int joined;				/* "join": the number of the network that is never saved, 0: none */
	struct ap kept;				/* the saved one whose place it has taken (ssid "": none) */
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

/* pread of exactly n bytes */
static int rd(int fd, long off, void *b, size_t n)
{
	return pread(fd, b, n, off) == (ssize_t)n ? 0 : -1;
}

/* the newest complete record of the settings sector (SECTOR bytes at off): the sector is walked by 4-byte reads of
 * the record markers, then only that record is read (at most 5380 bytes: no buffer for the whole sector) */
static int load(const char *file, long off, struct cfg *c)
{
	static uint8_t s[5380];			/* the largest record */
	static const unsigned sizes[] = { 5356, 5372, 5380 };
	const uint8_t *d = NULL;
	unsigned o = 0, k, best = 0, wifi;
	uint8_t w[4];
	int fd = open(file, O_RDONLY);

	if (fd < 0 || rd(fd, off, w, 4)) {
		warn("networkd: cannot read %s @0x%lx: %s\n", file, off, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	memset(c, 0, sizeof(*c));
	while (o + 8 < SECTOR && !rd(fd, off + o, w, 4) && le32(w) == REC_START) {
		for (k = 0; k < 3; k++)
			if (o + 8 + sizes[k] <= SECTOR && !rd(fd, off + o + 4 + sizes[k], w, 4) && le32(w) == REC_END)
				break;
		if (k == 3)
			break;
		best = o + 4;			/* the data of the newest complete record so far */
		c->n = sizes[k];
		o += sizes[k] + 8;
	}
	if (best && !rd(fd, off + best, s, c->n))
		d = s;
	else if (best) {
		warn("networkd: cannot read %s @0x%lx: %s\n", file, off + best, strerror(errno));
		close(fd);
		return -1;
	}
	close(fd);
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
	if (c->n_ap > FW_MAX_AP)
		c->n_ap = 0;				/* firmware: bad header -> list cleared */
	for (k = 0; k < (unsigned)c->n_ap; k++) {
		const uint8_t *e = d + wifi + 4 + 0xB4 * k;	/* wifi_ap_info: ssid[32] enc u32 key_idx pwd[136] */

		cstr(c->ap[k].ssid, e, 32);
		c->ap[k].enc = le32(e + 0x20);
		cstr(c->ap[k].key, e + 0x25, 136);
	}
	return 0;
}

/* imported networks: only open (no key) or a passphrase (8..63) count; WEP and the like are dropped */
static void import_fix(struct cfg *c)
{
	int i, n = 0;

	for (i = 0; i < c->n_ap; i++) {
		struct ap *a = &c->ap[i];
		size_t l = strlen(a->key);

		if (a->enc == ENC_NONE)
			a->key[0] = 0;
		else if (l < 8 || l > 63 || a->enc == 1 || a->enc == 2) {
			warn("networkd: import: network %d (%s) skipped: no WPA passphrase\n", i + 1, enc_name(a->enc));
			continue;
		}
		a->enc = a->key[0] ? ENC_WPA2_AES : ENC_NONE;
		c->ap[n++] = *a;
	}
	c->n_ap = n;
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
		say("  %d: \"%s\" key %s\n", i + 1, show ? c->ap[i].ssid : "*",
		       show ? c->ap[i].key : (c->ap[i].key[0] ? "*" : "- (open)"));
}

/* ---- /etc/networkd.conf ---- */
static const char *conf_path = CONF_FILE;

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* "..." with \" \\ \xHH (ctl_quote's form) -> out (at most max-1 bytes, no NUL); the rest after the closing quote, or NULL */
static char *unquote(char *s, char *out, size_t max)
{
	size_t n = 0;

	if (*s != '"')
		return NULL;
	for (s++; *s && *s != '"'; s++) {
		int c = (unsigned char)*s;

		if (c == '\\') {
			s++;
			if (*s == '"' || *s == '\\')
				c = *s;
			else if (*s == 'x' && hexv(s[1]) >= 0 && hexv(s[2]) >= 0) {
				c = hexv(s[1]) * 16 + hexv(s[2]);
				s += 2;
			} else
				return NULL;
		}
		if (!c || n + 1 >= max)
			return NULL;
		out[n++] = (char)c;
	}
	if (*s != '"')
		return NULL;
	out[n] = 0;
	return s + 1;
}

/* the next argument of *p: "quoted" (unquote) or a word up to a blank; 0, or -1 when it is malformed */
static int arg_take(char **p, char *out, size_t max)
{
	char *s = *p, *e;

	while (*s == ' ' || *s == '\t')
		s++;
	if (*s == '"') {
		if (!(e = unquote(s, out, max)) || (*e && *e != ' ' && *e != '\t'))
			return -1;
	} else {
		for (e = s; *e && *e != ' ' && *e != '\t'; e++)
			;
		if ((size_t)(e - s) >= max)
			return -1;
		memcpy(out, s, (size_t)(e - s));
		out[e - s] = 0;
	}
	while (*e == ' ' || *e == '\t')
		e++;
	*p = e;
	return 0;
}

static int ip4(const char *s, uint32_t *out);

/* one "key=value" line into c; 0, or -1 (reported) */
/* the interface names: eth0, wlan0..wlan9 (constant strings: st.ifn and st.force point at them) */
static const char *const wl_names[] = { "wlan0", "wlan1", "wlan2", "wlan3", "wlan4", "wlan5", "wlan6", "wlan7", "wlan8",
					 "wlan9" };

static const char *if_name(const char *n)
{
	if (!strcmp(n, "eth0"))
		return "eth0";
	for (size_t i = 0; i < sizeof(wl_names) / sizeof(wl_names[0]); i++)
		if (!strcmp(n, wl_names[i]))
			return wl_names[i];
	return NULL;
}

/* networkd.conf: the numbers N of the wifiN lines kept in c->ap (sorted, at most MAX_AP: the lowest ones), and the
 * lowest N that did not fit */
struct confst {
	int nr[MAX_AP];
	int over;
};

static void ap_put(struct cfg *c, struct confst *cs, int nr, const struct ap *a, int no, const char *k)
{
	int i, j;

	for (i = 0; i < c->n_ap && cs->nr[i] < nr; i++)
		;
	if (i < c->n_ap && cs->nr[i] == nr) {
		warn("networkd: %s:%d: %s given twice: the last one counts\n", conf_path, no, k);
		c->ap[i] = *a;
		return;
	}
	if (c->n_ap == MAX_AP) {
		int lost = i == MAX_AP ? nr : cs->nr[MAX_AP - 1];

		if (!cs->over || lost < cs->over)
			cs->over = lost;
		if (i == MAX_AP)
			return;
		c->n_ap--;			/* the highest number goes */
	}
	for (j = c->n_ap; j > i; j--) {
		c->ap[j] = c->ap[j - 1];
		cs->nr[j] = cs->nr[j - 1];
	}
	c->ap[i] = *a;
	cs->nr[i] = nr;
	c->n_ap++;
}

static int conf_line(char *l, int no, struct cfg *c, struct confst *cs)
{
	char *v = strchr(l, '='), *k = l;
	uint32_t a, b;

	if (!v) {
		warn("networkd: %s:%d: no '='\n", conf_path, no);
		return -1;
	}
	*v++ = 0;
	if (!strcmp(k, "name")) {
		if (strlen(v) > 32)
			goto bad;
		strcpy(c->name, v);
	} else if (!strcmp(k, "iface")) {
		if (strcmp(v, "auto") && !if_name(v)) {
			c->iface[0] = 0;
			goto bad;
		}
		snprintf(c->iface, sizeof(c->iface), "%s", strcmp(v, "auto") ? v : "");
	} else if (!strcmp(k, "address")) {
		if (strcmp(v, "dhcp") && strcmp(v, "static"))
			goto bad;
		c->dhcp = !strcmp(v, "dhcp");
	} else if (!strcmp(k, "ip") || !strcmp(k, "mask") || !strcmp(k, "gw")) {
		if (ip4(v, &a))
			goto bad;
		memcpy(k[0] == 'i' ? &c->ip : k[0] == 'm' ? &c->mask : &c->gw, &a, 4);
	} else if (!strcmp(k, "dns")) {
		char *comma = strchr(v, ',');

		b = 0;
		if (comma)
			*comma++ = 0;
		if (ip4(v, &a) || (comma && ip4(comma, &b)))
			goto bad;
		c->dns[0] = a;
		c->dns[1] = b;
	} else if (!strcmp(k, "prefer")) {
		if ((c->prefer = !strcmp(v, "eth") ? 1 : !strcmp(v, "wlan") ? 2 : -1) < 0) {
			c->prefer = 0;
			goto bad;
		}
	} else if (!strncmp(k, "wifi", 4) && k[4] >= '1' && k[4] <= '9' && strspn(k + 4, "0123456789") == strlen(k + 4) &&
		   strlen(k + 4) <= 2) {
		int nr = atoi(k + 4);		/* wifi1..wifi99: the order; written back as 1..n */
		struct ap a;

		memset(&a, 0, sizeof(a));
		if (arg_take(&v, a.ssid, sizeof(a.ssid)) || !a.ssid[0] || (*v && arg_take(&v, a.key, sizeof(a.key))) || *v ||
		    (a.key[0] && (strlen(a.key) < 8 || strlen(a.key) > 63)))
			goto bad;
		a.enc = a.key[0] ? ENC_WPA2_AES : ENC_NONE;
		ap_put(c, cs, nr, &a, no, k);
	} else if (!strncmp(k, "wpa3", 4) && k[4] >= '1' && k[4] <= '9' && strspn(k + 4, "0123456789") == strlen(k + 4)) {
		int nr = atoi(k + 4);

		if (strcmp(v, "yes") && strcmp(v, "no"))
			goto bad;
		for (int i = 0; i < c->n_ap; i++)
			if (cs->nr[i] == nr)
				c->ap[i].strong = v[0] == 'y';
	} else {
		warn("networkd: %s:%d: unknown key %s: ignored\n", conf_path, no, k);
		return -1;
	}
	return 0;
bad:
	warn("networkd: %s:%d: bad value for %s: ignored\n", conf_path, no, k);
	return -1;
}

/* 0 read, -1 no such file, -2 other error */
static int conf_load(struct cfg *c)
{
	struct confst cs;
	FILE *f = fopen(conf_path, "r");
	char l[512];
	int no = 0;

	if (!f)
		return errno == ENOENT ? -1 : -2;
	memset(&cs, 0, sizeof(cs));
	memset(c, 0, sizeof(*c));
	c->dhcp = 1;
	while (fgets(l, sizeof(l), f)) {
		char *p = l + strspn(l, " \t"), *e = p + strcspn(p, "\r\n");

		no++;
		while (e > p && (e[-1] == ' ' || e[-1] == '\t'))
			e--;
		*e = 0;
		if (*p && *p != '#')
			conf_line(p, no, c, &cs);
	}
	fclose(f);
	if (cs.over)
		warn("networkd: %s: more than %d networks: wifi%d and later ignored\n", conf_path, MAX_AP, cs.over);
	if (!c->dhcp && (!c->ip || !c->mask)) {
		warn("networkd: %s: address=static without ip/mask: DHCP\n", conf_path);
		c->dhcp = 1;
	}
	return 0;
}

static size_t addf(char *b, size_t n, size_t max, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static size_t addf(char *b, size_t n, size_t max, const char *fmt, ...)
{
	va_list ap;
	int r;

	if (n >= max)
		return n;
	va_start(ap, fmt);
	r = vsnprintf(b + n, max - n, fmt, ap);
	va_end(ap);
	return r < 0 ? n : n + (size_t)r;
}

/* 1 if the file holds exactly the n bytes of t (compared in pieces: no second buffer) */
static int same_file(const char *path, const char *t, size_t n)
{
	char b[256];
	size_t pos = 0;
	ssize_t r;
	int fd = open(path, O_RDONLY | O_CLOEXEC), same = 1;

	if (fd < 0)
		return 0;
	while (same && (r = read(fd, b, sizeof(b))) > 0) {
		if (pos + (size_t)r > n || memcmp(b, t + pos, (size_t)r))
			same = 0;
		pos += (size_t)r;
	}
	if (same && r < 0)
		same = 0;
	close(fd);
	return same && pos == n;
}

/* write c to networkd.conf (mode 0600: keys): only when the text differs from the file; tmp + fsync + rename */
static int conf_save(const struct cfg *c)
{
	static char t[8192];
	char a[4][16], q[4 * 136 + 3], tmp[128];
	size_t n = 0;
	int fd, i, nr = 0;

	nc_ipstr(c->ip, a[0]); nc_ipstr(c->mask, a[1]); nc_ipstr(c->gw, a[2]); nc_ipstr(c->dns[0], a[3]);
	n = addf(t, n, sizeof(t),
		"# networkd: the network settings.  Written by networkd (\"network dhcp|static|iface|prefer|add|forget\");\n"
		"# by hand: edit, then \"network reload\" (or restart networkd).  A missing file is imported again from\n"
		"# the receiver's own settings in the flash (userdb), once.\n"
		"#\n"
		"# name=NAME              DHCP host name (up to 32 characters)\n"
		"# iface=auto|eth0|wlanN  auto: chosen by prefer=; eth0/wlanN: only that one\n"
		"# prefer=eth|wlan        (iface=auto) eth: eth0 as soon as it has a cable (Wi-Fi is dropped), else Wi-Fi;\n"
		"#                        wlan: Wi-Fi when an adapter is there, else eth0.  Not set: keep the interface\n"
		"#                        that works (eth0 while it has a cable, Wi-Fi while it is connected).  Wi-Fi: the\n"
		"#                        adapter in use while it is there, else the lowest wlanN\n"
		"# address=dhcp|static    static: ip, mask, gw (0.0.0.0: no default route), dns=A[,B]\n"
		"# wifiN=SSID [KEY]       saved Wi-Fi networks, tried in the order of N (at most %d).  With a KEY (passphrase,\n"
		"#                        8..63 characters) the strongest the AP offers: WPA3-SAE, WPA2-PSK with MFP,\n"
		"#                        WPA2-PSK; without: OWE, open.  A value with blanks in \"...\" (\\\" and \\\\ inside;\n"
		"#                        \\xHH for a byte outside 0x20..0x7E); without quotes it ends at the first blank.\n"
		"# wpa3N=yes              written once WPA3-SAE / OWE has worked with network N: WPA2-PSK / open are refused\n"
		"#                        there from then on (delete the line, or add the network again, if the AP has lost it)\n",
		MAX_AP);
	n = addf(t, n, sizeof(t), "name=%s\niface=%s\n%s\naddress=%s\nip=%s\nmask=%s\ngw=%s\ndns=%s", c->name,
		 c->iface[0] ? c->iface : "auto",
		 c->prefer == 1 ? "prefer=eth" : c->prefer == 2 ? "prefer=wlan" : "#prefer=eth",
		 c->dhcp ? "dhcp" : "static", a[0], a[1], a[2], a[3]);
	if (c->dns[1]) {
		nc_ipstr(c->dns[1], a[3]);
		n = addf(t, n, sizeof(t), ",%s", a[3]);
	}
	n = addf(t, n, sizeof(t), "\n");
	for (i = 0; i < c->n_ap; i++) {
		const struct ap *a = i + 1 == c->joined ? &c->kept : &c->ap[i];

		if (!a->ssid[0])
			continue;		/* joined for this run only */
		ctl_quote(q, a->ssid);
		n = addf(t, n, sizeof(t), "wifi%d=%s", ++nr, q);
		if (a->key[0]) {
			ctl_quote(q, a->key);
			n = addf(t, n, sizeof(t), " %s", q);
		}
		n = addf(t, n, sizeof(t), a->strong ? "\nwpa3%d=yes\n" : "\n", nr);
	}
	if (n >= sizeof(t))
		return -1;
	if (same_file(conf_path, t, n))
		return 0;			/* unchanged: no flash write */
	snprintf(tmp, sizeof(tmp), "%s.tmp", conf_path);
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) < 0 || write(fd, t, n) != (ssize_t)n ||
	    fsync(fd)) {
		warn("networkd: %s: %s\n", tmp, strerror(errno));
		if (fd >= 0)
			close(fd);
		unlink(tmp);
		return -1;
	}
	close(fd);
	if (rename(tmp, conf_path)) {
		warn("networkd: %s: %s\n", conf_path, strerror(errno));
		unlink(tmp);
		return -1;
	}
	say("networkd: %s written\n", conf_path);
	return 0;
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
	int strong_new;			/* an ap.strong was set: networkd.conf is written when the link is up */
	uint8_t ext_fails[MAX_AP];	/* consecutive SAE / OWE failures that count toward the fallback */
	int ext;			/* the attempt in progress is SAE or OWE (a failure may fall back) */
#endif
	uint8_t owe_priv[EC_SCALAR], owe_pub[EC_POINT];
	struct sae sae;
	int sae_stage;			/* SAE: 0 commit sent, 1 confirm sent, 2 done */
	int sae_tokens;			/* anti-clogging tokens answered in this attempt */
	int sae_resent;			/* confirms sent again for a repeated AP commit */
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

static int no_ip;		/* -n: no address, route or DNS of our own (a second adapter, for tests) */

static void addr_down(void)
{
	if (no_ip)
		return;
	if (st.dhcp_on)
		dhcp_stop(&st.dhcp);
	st.dhcp_on = 0;
	nc_route(st.ifn, 0);
	nc_addr(st.ifn, 0, 0);
}

static void addr_up(void)
{
	char a[16], m[16], g[16];

	if (no_ip) {
		say("ip: -n: no address configured\n");
		return;
	}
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
	int ext = !(st.no_ext & 1u << i), only = a->strong;
	int psk = b->rsn_ok && b->akm;		/* a WPA2-PSK fallback exists (open: no privacy bit) */

	if (only || (a->enc == ENC_NONE ? b->privacy : !psk))
		ext = 1;			/* WPA3-only / OWE-only BSS: no fallback, so a failure does not rule SAE / OWE out */

	if (a->enc == ENC_NONE) {
		if (ext && b->rsn_ok && (b->akms & 1u << WPA_AKM_OWE))
			return WPA_AKM_OWE;
		return b->privacy || only ? -1 : 0;	/* an OWE BSS may set the privacy bit: only the OWE check above takes it */
	}
	if (!b->rsn_ok)
		return -1;			/* security does not match / no suite we know */
	if (ext && b->mfpc && (b->akms & 1u << WPA_AKM_SAE))
		return WPA_AKM_SAE;		/* SAE needs PMF */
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

	explicit_bzero(st.owe_priv, sizeof(st.owe_priv));
	explicit_bzero(&st.sae, sizeof(st.sae));
	if (!st.ext)
		return;
	st.ext = 0;
	if (how == EXT_NOCOUNT || st.c.ap[i].strong)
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
	if (!st.c.ap[st.cur].strong)
		st.c.ap[st.cur].strong = st.strong_new = 1;
}

/* the link is up */
static void ext_link_up(void)
{
	if (st.ext)
		ext_good();			/* SAE / OWE link: no WPA2-PSK / open for this network any more */
	st.no_ext = 0;				/* SAE / OWE are tried again at the next connect */
	memset(st.ext_fails, 0, sizeof(st.ext_fails));
	st.ext = 0;
	if (st.strong_new)
		conf_save(&st.c);
	st.strong_new = 0;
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

/* the connect request for the attempt set up in st.wpa / st.bss */
static int wifi_connect(const struct ap *a)
{
	if (st.wpa.akm == WPA_AKM_SAE)
		return sae_start(a);
	if (st.wpa.akm == WPA_AKM_OWE)
		return owe_start(a);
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
	int status, ev = nl_event(&st.nl, st.ifindex, &status);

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
		if (st.c.ap[st.cur].enc == ENC_NONE) {
			event("wifi: associated (open)%s", "");
			wifi_up();
		} else {
			go(S_HANDSHAKE, 10);		/* M1 comes from the AP */
		}
		break;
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
		if (st.state == S_CONNECT && st.wpa.akm == WPA_AKM_SAE)
			nl_deauth(&st.nl, st.ifindex, st.bss.bssid);	/* an authentication may still be pending */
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
		nl_event(&st.nl, st.ifindex, &s);
}

/*
 * The interface to use.  iface=eth0|wlan0 (or -i): only that one.  iface=auto by prefer=:
 *   eth   eth0 with a cable, else wlan0, else eth0 (waits for a cable)
 *   wlan  wlan0 when the adapter is there, else eth0
 *   none  keep the one in use while it works (eth0: cable; wlan0: connected, or no cable on eth0); else as eth
 */
static const char *pick_if(void)
{
	int eth = nc_index("eth0") != 0, cable = eth && nc_carrier("eth0");
	const char *wl = NULL;

	if (st.ifn && st.wifi && nc_index(st.ifn))
		wl = st.ifn;			/* the adapter in use */
	for (size_t i = 0; !wl && i < sizeof(wl_names) / sizeof(wl_names[0]); i++)
		if (nc_index(wl_names[i]))
			wl = wl_names[i];

	if (st.force)
		return nc_index(st.force) ? st.force : NULL;
	if (st.c.prefer == 2)
		return wl ? wl : eth ? "eth0" : NULL;
	if (st.c.prefer == 0 && st.ifn) {
		if (!strcmp(st.ifn, "eth0") && cable)
			return "eth0";
		if (st.wifi && wl == st.ifn && (st.state == S_UP || !cable))
			return wl;
	}
	if (cable)
		return "eth0";
	if (wl)
		return wl;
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

static void pmk_one(struct ap *a)
{
	if (a->enc != ENC_NONE && supported(a->enc))
		wpa_pmk(a->key, (const uint8_t *)a->ssid, strlen(a->ssid), a->pmk);
}

static void pmk_all(void)
{
	for (int i = 0; i < st.c.n_ap; i++)
		pmk_one(&st.c.ap[i]);
	st.pmk_ok = 1;
}

static void iface_apply(void)
{
	st.force = st.c.iface[0] ? if_name(st.c.iface) : NULL;
}

static int attach(const char *ifn)
{
	st.ifn = ifn;
	st.ifindex = nc_index(ifn);
	{
		char ph[64];

		snprintf(ph, sizeof(ph), "/sys/class/net/%s/phy80211", ifn);	/* wlanN, wlx..., any name */
		st.wifi = access(ph, F_OK) == 0;
	}
	nc_up(ifn);
	nc_hwaddr(ifn, st.mac);
	event("interface: %s", ifn);
	if (!st.wifi) {
		if (!st.force && !nc_carrier(ifn))
			say("%s: no cable; waiting for a cable or Wi-Fi\n", ifn);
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
	if (!st.pmk_ok)				/* PBKDF2, 4096 x HMAC-SHA1 each: only when Wi-Fi is used */
		pmk_all();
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
		ctl_line(k, "only=%d", st.pref + 1);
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
			ctl_end(k, "err scan: %s", on ? "no results" : "Wi-Fi no longer in use");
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
		ctl_end(k, "err scan: Wi-Fi not in use");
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
		ctl_end(k, "err connect: Wi-Fi not in use");
		return;
	}
	if (*arg) {
		for (int j = 0; i < 0 && j < st.c.n_ap; j++)	/* a name first: it may be all digits */
			if (!strcmp(st.c.ap[j].ssid, arg))
				i = j;
		if (i < 0 && v >= 1 && v <= st.c.n_ap)
			i = (int)v - 1;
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
 * It takes a free slot or the last one's place (which comes back with "forget" or a restart of networkd) and connects to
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
	if (st.c.joined) {			/* the place of the one joined before */
		i = st.c.joined - 1;
	} else if (st.c.n_ap < MAX_AP) {
		i = st.c.n_ap++;
		memset(&st.c.kept, 0, sizeof(st.c.kept));
	} else {
		i = MAX_AP - 1;
		st.c.kept = st.c.ap[i];
	}
	st.c.joined = i + 1;
	a = &st.c.ap[i];
	memset(a, 0, sizeof(*a));
	memcpy(a->ssid, arg, strlen(arg));		/* (the lengths are checked above; a was cleared) */
	memcpy(a->key, pass, strlen(pass));
	a->enc = ENC_WPA2_MIXED;
	wpa_pmk(a->key, (const uint8_t *)a->ssid, strlen(a->ssid), a->pmk);	/* (the PBKDF2: about a second) */
#ifdef WPA_EXT_AKM
	st.no_ext &= ~(1u << i);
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
	conf_save(&st.c);
	readdr();
	ctl_end(k, "ok static");
}

/* a saved network by number (1..n) or SSID: its index, or -1 */
static int ap_find(const char *a)
{
	long v = parse_num(a);

	if (v >= 1 && v <= st.c.n_ap)
		return (int)v - 1;
	for (int j = 0; j < st.c.n_ap; j++)
		if (!strcmp(st.c.ap[j].ssid, a))
			return j;
	return -1;
}

/* add SSID [PASSPHRASE]: open without one, else WPA2-PSK; a saved SSID gets the new key (its place stays) */
static void cmd_add(struct ctl_client *k, char *arg)
{
	struct ap a;
	int i;

	memset(&a, 0, sizeof(a));
	if (arg_take(&arg, a.ssid, sizeof(a.ssid)) || !a.ssid[0] || (*arg && arg_take(&arg, a.key, sizeof(a.key))) || *arg) {
		ctl_end(k, "err add: usage: add SSID [PASSPHRASE] (quote with \"...\": \\\" \\\\ \\xHH)");
		return;
	}
	a.enc = a.key[0] ? ENC_WPA2_AES : ENC_NONE;
	if (a.key[0] && (strlen(a.key) < 8 || strlen(a.key) > 63)) {
		ctl_end(k, "err add: the passphrase has 8..63 characters");
		return;
	}
	for (i = 0; i < st.c.n_ap && strcmp(st.c.ap[i].ssid, a.ssid); i++)
		;
	if (i == MAX_AP || (i + 1 == st.c.joined && st.c.kept.ssid[0])) {
		ctl_end(k, "err add: %d networks saved already (forget one)", MAX_AP);
		return;
	}
	if (st.pmk_ok)
		pmk_one(&a);			/* else the first Wi-Fi attach computes them all */
	st.c.ap[i] = a;
	if (i + 1 == st.c.joined)
		st.c.joined = 0;		/* saved from now on */
	if (i == st.c.n_ap)
		st.c.n_ap++;
	conf_save(&st.c);
	say("control: add network %d\n", i + 1);
	if (st.wifi && st.state != S_UP && !st.held)
		restart();			/* try it now */
	ctl_end(k, "ok add %d", i + 1);
}

static void cmd_forget(struct ctl_client *k, const char *arg)
{
	int i = *arg ? ap_find(arg) : -1, cur = st.wifi && st.state >= S_CONNECT && st.state <= S_UP && st.cur == i;

	if (i < 0) {
		ctl_end(k, "err forget: no such saved network (see list)");
		return;
	}
	if (i + 1 == st.c.joined && st.c.kept.ssid[0]) {	/* the saved one has its place again */
		st.c.ap[i] = st.c.kept;
		st.c.joined = 0;
		memset(&st.c.kept, 0, sizeof(st.c.kept));
	} else {
		memmove(&st.c.ap[i], &st.c.ap[i + 1], sizeof(st.c.ap[0]) * (size_t)(st.c.n_ap - i - 1));
		st.c.n_ap--;
		memset(&st.c.ap[st.c.n_ap], 0, sizeof(st.c.ap[0]));
		if (st.c.joined)
			st.c.joined = i + 1 == st.c.joined ? 0 : st.c.joined - (i + 1 < st.c.joined);
		if (st.cur > i)
			st.cur--;		/* the network in use has moved up */
	}
#ifdef WPA_EXT_AKM
	st.no_ext = 0;				/* (they went by number) */
	memset(st.ext_fails, 0, sizeof(st.ext_fails));
#endif
	st.pref = -1;
	conf_save(&st.c);
	say("control: forget network %d\n", i + 1);
	if (cur)
		restart();
	ctl_end(k, "ok forget %d", i + 1);
}

/* networkd.conf again (edited by hand): everything applied, the link started over */
static void cmd_reload(struct ctl_client *k)
{
	struct cfg c;
	int r = conf_load(&c);

	if (r) {
		ctl_end(k, "err reload: %s: %s", conf_path, r == -1 ? "no such file" : strerror(errno));
		return;
	}
	st.c = c;
	st.pref = -1;
	st.pmk_ok = 0;
	if (st.wifi)
		pmk_all();
	iface_apply();
	st.retry_at = 0;
	say("control: reload\n");
	print_cfg(&st.c);
	restart();
	ctl_end(k, "ok reload");
}

void ctl_command(struct ctl_client *k, char *line)
{
	char *arg = line, *w = word(&arg), q[4 * 32 + 3];
	int i;

	if (*arg && (!strcmp(w, "status") || !strcmp(w, "scan") || !strcmp(w, "list") || !strcmp(w, "reconnect") ||
		     !strcmp(w, "disconnect") || !strcmp(w, "dhcp") || !strcmp(w, "version") || !strcmp(w, "help") || !strcmp(w, "reload") ||
		     !strcmp(w, "quit"))) {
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
		conf_save(&st.c);
		readdr();
		ctl_end(k, "ok dhcp");
	} else if (!strcmp(w, "static")) {
		cmd_static(k, arg);
	} else if (!strcmp(w, "iface")) {
		if (strcmp(arg, "auto") && !if_name(arg)) {
			ctl_end(k, "err iface: auto, eth0 or wlan0..wlan9");
			return;
		}
		snprintf(st.c.iface, sizeof(st.c.iface), "%s", strcmp(arg, "auto") ? arg : "");
		iface_apply();
		conf_save(&st.c);
		say("control: iface %s\n", st.force ? st.force : "auto");
		st.retry_at = 0;		/* hotplug() switches in this loop pass */
		ctl_end(k, "ok iface %s", st.force ? st.force : "auto");
	} else if (!strcmp(w, "prefer")) {
		int v = !strcmp(arg, "eth") ? 1 : !strcmp(arg, "wlan") ? 2 : !strcmp(arg, "none") ? 0 : -1;

		if (v < 0) {
			ctl_end(k, "err prefer: eth, wlan or none");
			return;
		}
		st.c.prefer = v;
		conf_save(&st.c);
		say("control: prefer %s\n", arg);
		st.retry_at = 0;		/* hotplug() switches in this loop pass */
		ctl_end(k, "ok prefer %s", arg);
	} else if (!strcmp(w, "add")) {
		cmd_add(k, arg);
	} else if (!strcmp(w, "forget")) {
		cmd_forget(k, arg);
	} else if (!strcmp(w, "reload")) {
		cmd_reload(k);
	} else if (!strcmp(w, "events") && (!*arg || !strcmp(arg, "on") || !strcmp(arg, "off"))) {
		k->events = strcmp(arg, "off") != 0;
		ctl_end(k, k->events ? "ok stream events" : "ok events off");
	} else if (!strcmp(w, "version")) {
		ctl_end(k, "ok networkd protocol " NETD_VERSION);
	} else if (!strcmp(w, "help")) {
		ctl_end(k, "ok status scan list connect [N|SSID] reconnect disconnect dhcp static IP MASK GW DNS [DNS2] "
			"iface auto|eth0|wlanN prefer eth|wlan|none add SSID [PASSPHRASE] join SSID PASSPHRASE forget N|SSID reload events [on|off] version quit");
	} else if (!strcmp(w, "quit")) {
		ctl_end(k, "ok bye");
		ctl_drop(k);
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
	const char *sock = NETD_SOCK;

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
		else if (!strcmp(a, "-c") && v)
			conf_path = argv[++i];
		else if (!strcmp(a, "-S") && v)
			sock = argv[++i];
		else if (!strcmp(a, "-n"))
			no_ip = 1;
		else {
			warn("usage: networkd [-c CONF] [-S SOCKET] [-n] [-f FILE] [-o OFFSET] [-i IF] [-p] [-s]\n");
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
	i = conf_load(&st.c);
	if (i == -2)
		warn("networkd: %s: %s: the flash settings, not saved\n", conf_path, strerror(errno));
	if (i) {				/* none (first start): imported from the flash settings, once */
		if (load(file, off, &st.c)) {
			memset(&st.c, 0, sizeof(st.c));
			st.c.dhcp = 1;
		}
		import_fix(&st.c);
		if (i == -1 && !print_only && !conf_save(&st.c))
			say("networkd: %s: imported from %s\n", conf_path, file);
	}
	{
		const char *forced = st.force;	/* -i wins over iface= */

		iface_apply();
		if (forced)
			st.force = forced;
	}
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
		say("waiting for %s\n", st.force ? st.force : "eth0 or a Wi-Fi adapter");
	for (;;) {
		struct pollfd p[5 + CTL_MAX];
		int n = 0, to = 1000, nfix, acc = 0;

		if (st.ctl < 0 && mono() >= st.ctl_retry) {	/* not fatal: the network comes up without it */
			mkdir("/run", 0755);
			if ((st.ctl = ctl_open(sock)) < 0) {
				warn("networkd: control socket %s: %s (retry in 10 s)\n", sock, strerror(errno));
				st.ctl_retry = mono() + 10;
			} else {
				say("control: %s\n", sock);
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
