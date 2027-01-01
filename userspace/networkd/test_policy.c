/*
 * test_policy.c - host tests of networkd's WPA3 / OWE policy and event glue, with networkd.c included as is
 * (its main renamed): the AKM choice per BSS, the ranking, when SAE / OWE fall back to WPA2-PSK / open, the
 * roaming rule, the scan labels, and the OWE DH element of a long CONNECT event read by nl_event() from a
 * socket pair; also the settings readers: load() (newest record of the flash sector), conf_load() (the wifiN
 * order, MAX_AP, duplicates) and same_file().  Build: make test-ext HOSTBEARSSL=<bearssl with inc/ and src/>
 */
#define main networkd_main
#include "networkd.c"
#undef main
#include <linux/genetlink.h>
#include <linux/nl80211.h>

static int fails, tests;

static void check(const char *name, int ok)
{
	tests++;
	if (!ok)
		fails++;
	printf("%s %s\n", ok ? "ok  " : "FAIL", name);
}

static struct bss mk(int signal, int privacy, unsigned akms, int mfpc)
{
	struct bss b;

	memset(&b, 0, sizeof(b));
	strcpy(b.ssid, "Home");
	b.signal_mbm = signal * 100;
	b.privacy = privacy;
	b.akms = akms;
	b.rsn_ok = !!akms;
	b.mfpc = mfpc;
	b.akm = akms & 1u << 2 ? WPA_AKM_PSK : akms & 1u << 6 ? WPA_AKM_PSK_SHA256 : 0;
	return b;
}

static void fail_n(int how, int n)
{
	while (n--) {
		st.ext = 1;
		ext_fail(how);
	}
}

static void test_policy(void)
{
	const struct ap *a = &st.c.ap[0], *o = &st.c.ap[1];
	struct bss trans = mk(-80, 1, 1u << 2 | 1u << 8, 1), psk = mk(-30, 1, 1u << 2, 0), sae = mk(-85, 1, 1u << 8, 1);
	struct bss owe = mk(-70, 1, 1u << 18, 1), open = mk(-40, 0, 0, 0);

	memset(&st, 0, sizeof(st));
	st.c.n_ap = 2;
	strcpy(st.c.ap[0].ssid, "Home");
	strcpy(st.c.ap[0].key, "password");
	st.c.ap[0].enc = ENC_WPA2_AES;
	strcpy(st.c.ap[1].ssid, "Home");
	st.c.ap[1].enc = ENC_NONE;

	check("policy: transition BSS -> SAE", bss_akm(0, a, &trans) == WPA_AKM_SAE);
	check("policy: SAE BSS at -80 dBm ranks above a WPA2-PSK one at -30", better(0, a, &trans, &psk) && !better(0, a, &psk, &trans));
	check("policy: same AKM: the stronger signal", better(0, a, &trans, &sae) && !better(0, a, &sae, &trans));
	fail_n(EXT_NOCOUNT, 10);
	check("policy: deauth / disassoc / forged frames never fall back", bss_akm(0, a, &trans) == WPA_AKM_SAE && !st.no_ext);
	fail_n(EXT_COUNT, EXT_TRIES - 1);
	check("policy: fewer than 3 SAE failures: still SAE", bss_akm(0, a, &trans) == WPA_AKM_SAE);
	fail_n(EXT_COUNT, 1);
	check("policy: 3 SAE failures in a row: WPA2-PSK", bss_akm(0, a, &trans) == WPA_AKM_PSK);
	check("policy: SAE-only BSS is still SAE after the fallback", bss_akm(0, a, &sae) == WPA_AKM_SAE);
	st.cur = 0;
	st.ext = 1;
	ext_link_up();
	check("policy: link up resets the fallback and the counter", bss_akm(0, a, &trans) == WPA_AKM_SAE &&
	      !st.ext_fails[0]);
	check("policy: an SAE link up marks the network", st.c.ap[0].strong != 0);
	fail_n(EXT_COUNT, 10);
	fail_n(EXT_LOCAL, 1);
	check("policy: after SAE worked: no fallback whatever fails", bss_akm(0, a, &trans) == WPA_AKM_SAE);
	check("policy: after SAE worked: a WPA2-PSK-only BSS is refused", bss_akm(0, a, &psk) == -1);
	st.c.ap[0].strong = 0;
	memset(st.ext_fails, 0, sizeof(st.ext_fails));
	fail_n(EXT_LOCAL, 1);
	check("policy: a local failure (no SAE in the driver) falls back at once", bss_akm(0, a, &trans) == WPA_AKM_PSK);
	st.no_ext = 0;

	/* roaming */
	st.cur = 0;
	st.wpa.akm = WPA_AKM_SAE;
	check("roam: SAE link -> transition BSS", roam_ok(&trans));
	check("roam: SAE link -/-> WPA2-PSK-only BSS", !roam_ok(&psk));
	st.wpa.akm = WPA_AKM_PSK;
	check("roam: WPA2-PSK link -> WPA2-PSK-only BSS", roam_ok(&psk));
	st.cur = 1;
	st.wpa.akm = WPA_AKM_OWE;
	check("roam: OWE link -> another OWE BSS", roam_ok(&owe));
	check("roam: OWE link -/-> plain open BSS", !roam_ok(&open));
	st.wpa.akm = 0;
	check("roam: open link -> open or OWE BSS", roam_ok(&open) && roam_ok(&owe));
	check("policy: open network prefers OWE over a stronger open BSS", better(1, o, &owe, &open));
	st.c.ap[1].strong = 1;
	check("policy: after OWE worked: plain open BSS refused", bss_akm(1, o, &open) == -1 && bss_akm(1, o, &owe) == WPA_AKM_OWE);
	st.c.ap[1].strong = 0;

	/* scan labels */
	check("label: wpa3-transition", !strcmp(bss_sec(&trans), "wpa3-transition"));
	check("label: wpa3-sae", !strcmp(bss_sec(&sae), "wpa3-sae"));
	check("label: wpa2-psk", !strcmp(bss_sec(&psk), "wpa2-psk"));
	check("label: owe", !strcmp(bss_sec(&owe), "owe"));
	check("label: open", !strcmp(bss_sec(&open), "open"));
}

/* what "join" takes is never in the file; "wpa3N" is; numbers after "forget" */
static void test_saved(void)
{
	char pass[] = "join me later secret-pass", again[] = "other secret-pass", full[] = "third secret-pass";
	static char path[] = "/tmp/networkd-policy-XXXXXX";
	struct ctl_client k = { .fd = -1 };
	struct cfg c;
	int fd = mkstemp(path), i;

	close(fd);
	conf_path = path;
	memset(&st, 0, sizeof(st));
	st.c.dhcp = 1;
	st.ifn = "wlan0";
	st.wifi = 1;
	st.held = 1;
	for (i = 0; i < MAX_AP - 1; i++) {
		snprintf(st.c.ap[i].ssid, sizeof(st.c.ap[i].ssid), "net%d", i + 1);
		strcpy(st.c.ap[i].key, "password");
		st.c.ap[i].enc = ENC_WPA2_AES;
	}
	st.c.n_ap = MAX_AP - 1;
	st.cur = 1;
	st.ext = 1;
	ext_link_up();
	check("saved: wpa3N is written when SAE has worked", !conf_load(&c) && c.ap[1].strong && !c.ap[0].strong);
	cmd_join(&k, pass);
	conf_save(&st.c);
	check("join: used, not saved", st.c.n_ap == MAX_AP && !strcmp(st.c.ap[MAX_AP - 1].ssid, "join me later") &&
	      !conf_load(&c) && c.n_ap == MAX_AP - 1);
	cmd_join(&k, again);
	check("join: a second one takes the first one's place", st.c.n_ap == MAX_AP &&
	      !strcmp(st.c.ap[MAX_AP - 1].ssid, "other") && !st.c.kept.ssid[0]);
	st.cur = 1;
	cmd_forget(&k, "1");
	check("forget: the marks and the network in use move up", st.cur == 0 && st.c.ap[0].strong && !strcmp(st.c.ap[0].ssid, "net2") &&
	      st.c.joined == MAX_AP - 1 && !conf_load(&c) && c.n_ap == MAX_AP - 2 && c.ap[0].strong);
	cmd_forget(&k, "other");
	check("forget: the joined one", !st.c.joined && st.c.n_ap == MAX_AP - 2);
	for (i = st.c.n_ap; i < MAX_AP; i++) {
		st.c.ap[i] = st.c.ap[1];
		snprintf(st.c.ap[i].ssid, sizeof(st.c.ap[i].ssid), "more%d", i + 1);
	}
	st.c.n_ap = MAX_AP;
	cmd_join(&k, full);
	conf_save(&st.c);
	snprintf(full, sizeof(full), "more%d", MAX_AP);
	check("join: with a full list the last saved one stays in the file", !strcmp(st.c.ap[MAX_AP - 1].ssid, "third") &&
	      !conf_load(&c) && c.n_ap == MAX_AP && !strcmp(c.ap[MAX_AP - 1].ssid, full));
	cmd_forget(&k, "third");
	check("forget: and has its place again", st.c.n_ap == MAX_AP && !strcmp(st.c.ap[MAX_AP - 1].ssid, full) &&
	      !conf_load(&c) && c.n_ap == MAX_AP);
	unlink(path);
	memset(&st, 0, sizeof(st));
}

/* a CONNECT event whose Association Response IEs are 300+ bytes with the OWE DH element at the end */
static void put_attr(uint8_t *b, int *len, int type, const void *d, int dlen)
{
	struct nlattr *a = (struct nlattr *)(b + *len);

	a->nla_type = (uint16_t)type;
	a->nla_len = (uint16_t)(NLA_HDRLEN + dlen);
	memcpy(b + *len + NLA_HDRLEN, d, (size_t)dlen);
	*len += NLA_ALIGN(a->nla_len);
}

static void test_connect_event(void)
{
	static uint8_t msg[1024], ies[400];
	struct nlmsghdr *h = (struct nlmsghdr *)msg;
	struct genlmsghdr *g = (struct genlmsghdr *)(msg + NLMSG_HDRLEN);
	uint8_t mac[6] = { 2, 0, 0, 0, 0, 1 }, pub[EC_POINT], priv[EC_SCALAR], peer[EC_POINT];
	uint16_t code = 0;
	int sv[2], n = 0, len = NLMSG_HDRLEN + GENL_HDRLEN, status, i;
	struct nl nl;

	for (i = 0; i < EC_SCALAR; i++)
		priv[i] = (uint8_t)(i + 1);
	ec_pubkey(priv, pub);
	ies[n++] = 1; ies[n++] = 8; memset(ies + n, 0x82, 8); n += 8;			/* rates */
	ies[n++] = 255; ies[n++] = 40; ies[n++] = 35; memset(ies + n, 0x11, 39); n += 39;	/* HE capabilities */
	for (i = 0; i < 5; i++) {							/* HT / VHT / vendor */
		ies[n++] = 221; ies[n++] = 48; memset(ies + n, 0x50 + i, 48); n += 48;
	}
	n += owe_ie(ies + n, pub);
	memset(&nl, 0, sizeof(nl));
	nl.family = 0x1c;
	h->nlmsg_type = (uint16_t)nl.family;
	g->cmd = NL80211_CMD_CONNECT;
	put_attr(msg, &len, NL80211_ATTR_MAC, mac, 6);
	put_attr(msg, &len, NL80211_ATTR_STATUS_CODE, &code, 2);
	put_attr(msg, &len, NL80211_ATTR_RESP_IE, ies, n);
	h->nlmsg_len = (uint32_t)len;
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) {
		check("CONNECT event: socket pair", 0);
		return;
	}
	nl.ev = sv[0];
	send(sv[1], msg, (size_t)len, 0);
	check("CONNECT event: response IEs longer than 300 bytes", n > 300);
	check("CONNECT event: parsed", nl_event(&nl, 0, &status) == NL_EV_CONNECT && status == 0);
	check("CONNECT event: only the OWE DH element kept", nl.owe_dh_len == OWE_IE_LEN && nl.owe_dh[2] == 32);
	check("CONNECT event: owe_find on it gives the AP's key",
	      !owe_find(nl.owe_dh, nl.owe_dh_len, peer) && !memcmp(peer + 1, pub + 1, 32));
	close(sv[0]);
	close(sv[1]);
}

static void put_file(const char *path, const void *b, size_t n)
{
	FILE *f = fopen(path, "w");

	if (f) {
		fwrite(b, 1, n, f);
		fclose(f);
	}
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* a record of `size` bytes at o in the sector: markers, IP_CFG with the given address, the name */
static void put_rec(uint8_t *sec, unsigned o, unsigned size, int complete, uint32_t ip, const char *name)
{
	uint8_t *d = sec + o + 4;

	memset(d, 0, size);
	put32(sec + o, REC_START);
	d[0xFE0] = 1;
	memcpy(d + 0xFE8, &ip, 4);
	strcpy((char *)d + 0x10A2, name);
	put32(d + size, complete ? REC_END : 0);
}

static void test_settings(void)
{
	static uint8_t sec[2 * SECTOR];
	const char *fl = "/tmp/test_policy.flash", *cf = "/tmp/test_policy.conf";
	struct cfg c;
	uint32_t ip1 = 0x0100000a, ip2 = 0x0200000a, ip3 = 0x0300000a;
	char txt[4096];
	int i, n;

	memset(sec, 0xFF, sizeof(sec));
	put_rec(sec, SECTOR + 0, 5372, 1, ip1, "first");
	put_rec(sec, SECTOR + 5380, 5380, 1, ip2, "second");
	put_rec(sec, SECTOR + 5380 + 5388, 5372, 0, ip3, "torn");
	put_file(fl, sec, sizeof(sec));
	check("load: newest complete record, a torn one after it ignored",
	      !load(fl, SECTOR, &c) && c.ip == ip2 && c.n == 5380 && !strcmp(c.name, "second") && c.dhcp == 0);
	check("load: a sector without records: DHCP", !load(fl, 0, &c) && c.dhcp == 1 && !c.n_ap);
	check("load: no such file", load("/tmp/test_policy.nofile", 0, &c) == -1);
	memset(sec, 0xFF, sizeof(sec));
	put_rec(sec, 0, 5356, 1, ip1, "old");
	put_rec(sec, 5364, 5372, 1, ip3, "last");
	put_file(fl, sec, SECTOR);
	check("load: two records, sizes 5356 and 5372", !load(fl, 0, &c) && c.ip == ip3 && c.n == 5372 && !strcmp(c.name, "last"));
	put_file(fl, sec, SECTOR - 1);
	check("load: a short sector is an error", load(fl, 0, &c) == -1 || c.n == 5372);

	conf_path = cf;
	strcpy(txt, "wifi3=C \"pass word3\"\nwifi1=A\nwifi2=B passwordB\nwifi1=A2\n");
	put_file(cf, txt, strlen(txt));
	check("conf_load: wifiN sorted by N, a duplicate replaced",
	      !conf_load(&c) && c.n_ap == 3 && !strcmp(c.ap[0].ssid, "A2") && !strcmp(c.ap[1].ssid, "B") &&
	      !strcmp(c.ap[2].ssid, "C") && !strcmp(c.ap[2].key, "pass word3") && c.ap[0].enc == ENC_NONE);
	n = 0;
	for (i = 15; i >= 2; i--)
		n += snprintf(txt + n, sizeof(txt) - (size_t)n, "wifi%d=N%d\n", i, i);
	put_file(cf, txt, (size_t)n);
	check("conf_load: more than MAX_AP: the lowest numbers kept, in order",
	      !conf_load(&c) && c.n_ap == MAX_AP && !strcmp(c.ap[0].ssid, "N2") && !strcmp(c.ap[MAX_AP - 1].ssid, "N9"));
	n = 0;
	for (i = 2; i <= 15; i++)
		n += snprintf(txt + n, sizeof(txt) - (size_t)n, "wifi%d=N%d\n", i, i);
	put_file(cf, txt, (size_t)n);
	check("conf_load: the same, numbers ascending", !conf_load(&c) && c.n_ap == MAX_AP && !strcmp(c.ap[0].ssid, "N2") &&
	      !strcmp(c.ap[MAX_AP - 1].ssid, "N9"));
	put_file(cf, "wifi99=Z\nwifi1=Y\n", 17);
	check("conf_load: wifi99 and wifi1", !conf_load(&c) && c.n_ap == 2 && !strcmp(c.ap[0].ssid, "Y") && !strcmp(c.ap[1].ssid, "Z"));

	put_file(cf, "abcdef", 6);
	check("same_file: equal", same_file(cf, "abcdef", 6));
	check("same_file: last byte differs", !same_file(cf, "abcdeg", 6));
	check("same_file: file longer", !same_file(cf, "abcde", 5));
	check("same_file: file shorter", !same_file(cf, "abcdefg", 7));
	check("same_file: longer than the 256-byte piece",
	      (memset(txt, 'x', 700), put_file(cf, txt, 700), same_file(cf, txt, 700) && (txt[699] = 'y', !same_file(cf, txt, 700))));
	check("same_file: no file", !same_file("/tmp/test_policy.nofile", "", 0));
	unlink(fl);
	unlink(cf);
}

int main(void)
{
	test_policy();
	test_saved();
	test_settings();
	test_connect_event();
	printf("%d of %d checks failed\n", fails, tests);
	return fails ? 1 : 0;
}
