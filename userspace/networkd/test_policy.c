/*
 * test_policy.c - host tests of networkd's WPA3 / OWE policy and event glue, with networkd.c included as is
 * (its main renamed): the AKM choice per BSS, the ranking, when SAE / OWE fall back to WPA2-PSK / open, the
 * roaming rule, the scan labels, and the OWE DH element of a long CONNECT event read by nl_event() from a
 * socket pair.  Build: make test-ext HOSTBEARSSL=<bearssl with inc/ and src/>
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
	check("policy: an SAE link up marks the network", (st.ext_ok & 1) != 0);
	fail_n(EXT_COUNT, 10);
	fail_n(EXT_LOCAL, 1);
	check("policy: after SAE worked: no fallback whatever fails", bss_akm(0, a, &trans) == WPA_AKM_SAE);
	check("policy: after SAE worked: a WPA2-PSK-only BSS is refused", bss_akm(0, a, &psk) == -1);
	st.ext_ok = 0;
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
	st.ext_ok = 2;
	check("policy: after OWE worked: plain open BSS refused", bss_akm(1, o, &open) == -1 && bss_akm(1, o, &owe) == WPA_AKM_OWE);
	st.ext_ok = 0;

	/* scan labels */
	check("label: wpa3-transition", !strcmp(bss_sec(&trans), "wpa3-transition"));
	check("label: wpa3-sae", !strcmp(bss_sec(&sae), "wpa3-sae"));
	check("label: wpa2-psk", !strcmp(bss_sec(&psk), "wpa2-psk"));
	check("label: owe", !strcmp(bss_sec(&owe), "owe"));
	check("label: open", !strcmp(bss_sec(&open), "open"));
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
	check("CONNECT event: parsed", nl_event(&nl, &status) == NL_EV_CONNECT && status == 0);
	check("CONNECT event: only the OWE DH element kept", nl.owe_dh_len == OWE_IE_LEN && nl.owe_dh[2] == 32);
	check("CONNECT event: owe_find on it gives the AP's key",
	      !owe_find(nl.owe_dh, nl.owe_dh_len, peer) && !memcmp(peer + 1, pub + 1, 32));
	close(sv[0]);
	close(sv[1]);
}

int main(void)
{
	test_policy();
	test_connect_event();
	printf("%d of %d checks failed\n", fails, tests);
	return fails ? 1 : 0;
}
