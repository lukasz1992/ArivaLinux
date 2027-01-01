/* netset.c: the network and Wi-Fi settings.  What is shown is what networkd says; a change is a request to it, and
 * it keeps the settings itself. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ui.h"
#include "../svc/netd.h"

enum { R_STATE, R_IFACE, R_WIFI, R_MODE, R_ADDR, R_GW, R_DNS, R_ROWS };

enum { V_ADDR, V_MASK, V_GW, V_DNS };
static char addr[4][20];		/* the static address being entered: address, mask, gateway, DNS */
static int editing;
static int draft;			/* addr[] holds what was typed and could not be saved yet */
static const char *bad_set(void);

static int net_count(const struct page *p)
{
	(void)p;
	return R_ROWS;
}

static const char *state_text(const struct net_status *st)
{
	if (!st->known)
		return T("net.no_service");
	if (!strcmp(st->state, "up"))
		return T("val.connected");
	if (!strcmp(st->state, "scanning") || !strcmp(st->state, "connecting") || !strcmp(st->state, "dhcp"))
		return T("net.connecting");
	return T("net.offline");
}

/* "a,b" as networkd gives it: a blank between them, the unset ones (0.0.0.0) left out */
static const char *dns_list(const char *s)
{
	static char out[64];
	size_t len = 0;

	out[0] = 0;
	while (*s && len + 1 < sizeof(out)) {
		int n = (int)strcspn(s, ", ");

		if (n && !(n == 7 && !strncmp(s, "0.0.0.0", 7)))
			len += snprintf(out + len, sizeof(out) - len, "%s%.*s", len ? "  " : "", n, s);
		s += n;
		s += strspn(s, ", ");
	}
	return out;
}

/* an address typed into its own row: four numbers (the address: and the length of its prefix), the marked one takes
 * the digits */
static int ip_edit, ip_seg[5], ip_n, ip_at, ip_digits;	/* ip_digits 0: the next digit replaces the number */

static uint32_t ip_value(const char *s);
static int dotted(const char *s);

/* the ones at the top of a mask */
static int prefix_of(const char *mask)
{
	uint32_t m = ip_value(mask);
	int n = 0;

	while (m & 0x80000000u)
		m <<= 1, n++;
	return n;
}

static void with_prefix(char *out, size_t size, const char *ip, const char *mask)
{
	int n = prefix_of(mask);

	snprintf(out, size, "%.19s/%d", ip, n ? n : 24);
}

static void net_row(const void *page, int i, struct row *r)
{
	static const char *const label[R_ROWS] = { "net.state", "net.interface", "net.wifi", "net.addressing",
						   "net.address", "net.gateway", "net.dns" };
	static const int value_of[R_ROWS] = { [R_ADDR] = V_ADDR, [R_GW] = V_GW, [R_DNS] = V_DNS };
	const struct net_status *st = netd_status();
	const char *v = "";
	char with[32];

	(void)page;
	snprintf(r->label, sizeof(r->label), "%s", T(label[i]));
	switch (i) {
	case R_STATE: v = state_text(st); break;
	case R_IFACE: v = st->iface; r->arrows = 1; break;
	case R_WIFI: v = st->ssid[0] ? st->ssid : "›"; break;
	case R_MODE: v = !strcmp(st->mode, "static") ? T("val.static") : st->known ? "DHCP" : ""; r->arrows = 1; break;
	case R_ADDR:
		v = st->ip;
		if (dotted(st->ip)) {
			with_prefix(with, sizeof(with), st->ip, st->mask);
			v = with;
		}
		break;
	case R_GW: v = st->gw; break;
	case R_DNS: v = dns_list(st->dns); break;
	}
	if (ip_edit && i >= R_ADDR && value_of[i] == editing) {
		size_t len = 0;
		int k;

		for (k = 0; k < ip_n; k++) {
			len += snprintf(r->value + len, sizeof(r->value) - len, "%s", !k ? "" : k == 4 ? "/" : ".");
			if (k == ip_at)
				r->mark_at = len;
			len += snprintf(r->value + len, sizeof(r->value) - len, "%0*d", k == ip_at && ip_digits ? ip_digits : 1, ip_seg[k]);	/* as typed */
			if (k == ip_at)
				r->mark_len = len - r->mark_at;
		}
	} else if (draft && i >= R_ADDR) {
		if (i == R_ADDR) {
			with_prefix(with, sizeof(with), addr[V_ADDR], addr[V_MASK]);
			snprintf(r->value, sizeof(r->value), "* %s", with);
		} else {
			snprintf(r->value, sizeof(r->value), "* %.19s", addr[value_of[i]]);
		}
	} else {
		snprintf(r->value, sizeof(r->value), "%.63s", v && v[0] ? v : "—");
	}
}

static const char *net_help(const struct page *p, int i)
{
	(void)p;
	static char text[128];
	const char *why = draft && i >= R_ADDR ? bad_set() : NULL;

	if (ip_edit)
		return T("help.ip");
	if (why) {
		snprintf(text, sizeof(text), "%s: %s", T("net.unsaved"), T(why));
		return text;
	}
	return i == R_WIFI ? T("help.wifi") : i >= R_ADDR ? T("help.address") : NULL;
}

static void say(const char *request)
{
	if (!netd_say(request))
		ui_toast(T("net.no_service"));
}

static int dotted(const char *s)
{
	unsigned int a, b, c, d;
	char end;

	/* digits and dots only: no blanks, no signs, nothing that would be cut short */
	if (strlen(s) > 15 || strspn(s, "0123456789.") != strlen(s))
		return 0;
	return sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &end) == 4 && a < 256 && b < 256 && c < 256 && d < 256;
}

static uint32_t ip_value(const char *s)
{
	unsigned int a = 0, b = 0, c = 0, d = 0;

	sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d);
	return (uint32_t)a << 24 | b << 16 | c << 8 | d;
}

/* an address a machine can have: not 0.x, not loopback, not multicast or above */
static int unicast(uint32_t a)
{
	return a >> 24 && a >> 24 != 127 && a >> 24 < 224;
}

/* what is wrong with one value on its own: NULL, or the message's key */
static const char *bad_value(int i, const char *s)
{
	uint32_t a, host;

	if (!dotted(s))
		return "net.bad_address";
	a = ip_value(s);
	if (i == 1) {		/* ones, then zeros; /1 to /30 */
		host = ~a;
		return a && !(host & (host + 1)) && host >= 3 ? NULL : "net.bad_mask";
	}
	if (i >= 2 && !a)	/* no gateway, no DNS */
		return NULL;
	return unicast(a) ? NULL : i == 2 ? "net.bad_gw" : i == 3 ? "net.bad_dns" : "net.bad_address";
}

/* the four together */
static const char *bad_set(void)
{
	uint32_t ip = ip_value(addr[0]), mask = ip_value(addr[1]), gw = ip_value(addr[2]);
	const char *why;
	int i;

	for (i = 0; i < 4; i++)
		if ((why = bad_value(i, addr[i])))
			return why;
	if (!(ip & ~mask) || (ip & ~mask) == ~mask)
		return "net.bad_host";		/* the network's own or its broadcast address */
	/* 0.0.0.0: no gateway */
	if (gw && ((gw & mask) != (ip & mask) || gw == ip || !(gw & ~mask) || (gw & ~mask) == ~mask))
		return "net.bad_gw";
	return NULL;
}

static void send_static(void)
{
	char request[120];

	snprintf(request, sizeof(request), "static %s %s %s %s", addr[0], addr[1], addr[2], addr[3]);
	say(request);
}

/* the current address is what editing starts from */
static void take_current(void)
{
	const struct net_status *st = netd_status();
	const char *from[4] = { st->ip, st->mask, st->gw, st->dns };
	static const char *const otherwise[4] = { "192.168.1.54", "255.255.255.0", "192.168.1.1", "192.168.1.1" };
	int i;

	for (i = 0; i < 4; i++) {
		snprintf(addr[i], sizeof(addr[i]), "%.*s", (int)strcspn(from[i], ","), from[i]);
		if (!dotted(addr[i]))
			snprintf(addr[i], sizeof(addr[i]), "%s", otherwise[i]);
	}
}

/* what has been typed so far goes to networkd when the four values fit together */
static void check_and_send(void)
{
	const char *why = bad_set();

	draft = why != NULL;
	if (why)
		ui_toast(T(why));	/* kept here until the other values fit */
	else
		send_static();
}

static void ip_start(int which)
{
	unsigned int a[4] = { 0 };
	int k;

	editing = which;
	sscanf(addr[which], "%u.%u.%u.%u", &a[0], &a[1], &a[2], &a[3]);
	for (k = 0; k < 4; k++)
		ip_seg[k] = a[k] > 255 ? 255 : (int)a[k];
	ip_n = which == V_ADDR ? 5 : 4;
	ip_seg[4] = prefix_of(addr[V_MASK]);
	if (ip_seg[4] < 1 || ip_seg[4] > 30)
		ip_seg[4] = 24;
	ip_at = ip_digits = 0;
	ip_edit = 1;
}

/* the first address of the network the typed one is in (the second, should that be the receiver's own) */
static void default_gateway(uint32_t mask)
{
	uint32_t ip = ip_value(addr[V_ADDR]), gw = (ip & mask) + 1;

	if (gw == ip)
		gw++;
	snprintf(addr[V_GW], sizeof(addr[0]), "%u.%u.%u.%u", gw >> 24, gw >> 16 & 255, gw >> 8 & 255, gw & 255);
}

static void ip_done(void)
{
	ip_edit = 0;
	snprintf(addr[editing], sizeof(addr[0]), "%d.%d.%d.%d", ip_seg[0], ip_seg[1], ip_seg[2], ip_seg[3]);
	if (editing == V_ADDR) {
		int n = ip_seg[4] < 1 || ip_seg[4] > 30 ? 24 : ip_seg[4];
		uint32_t m = 0xffffffffu << (32 - n);

		snprintf(addr[V_MASK], sizeof(addr[0]), "%u.%u.%u.%u", m >> 24, m >> 16 & 255, m >> 8 & 255, m & 255);
		default_gateway(m);
	}
	check_and_send();
	page_refresh(ui_top());
}

/* digits go into the marked number, the arrows move the mark, OK takes the value, any other key gives up */
static void ip_key(int key)
{
	if (key >= K_0 && key <= K_9) {
		int max = ip_at == 4 ? 30 : 255;

		ip_seg[ip_at] = ip_digits ? ip_seg[ip_at] * 10 + key - K_0 : key - K_0;
		ip_digits++;
		if (ip_seg[ip_at] > max)
			ip_seg[ip_at] = max;
		/* full: no further digit could follow (zeros in front count as digits: 046 is 46) */
		if (ip_digits == 3 || ip_seg[ip_at] * 10 > max) {
			ip_digits = 0;
			if (ip_at < ip_n - 1)
				ip_at++;
		}
	} else if (key == K_LEFT || key == K_RIGHT) {
		ip_at = (ip_at + (key == K_RIGHT ? 1 : ip_n - 1)) % ip_n;
		ip_digits = 0;
	} else if (key == K_OK) {
		ip_done();
		return;
	} else {
		ip_edit = 0;
	}
	page_refresh(ui_top());
}

static void net_key(struct view *v, const struct page *p, int key, int cur)
{
	const struct net_status *st = netd_status();

	(void)v, (void)p;
	if (ip_edit) {
		ip_key(key);
		return;
	}
	if (cur == R_WIFI && (key == K_OK || key == K_RIGHT)) {
		ui_open(&page_view, &pg_wifi);
	} else if (cur == R_IFACE && (key == K_LEFT || key == K_RIGHT || key == K_OK)) {
		say(!strncmp(st->iface, "wlan", 4) ? "iface eth0" : "iface wlan0");
	} else if (cur == R_MODE && (key == K_LEFT || key == K_RIGHT || key == K_OK)) {
		if (!strcmp(st->mode, "static")) {
			draft = 0;
			say("dhcp");
		} else {
			if (!draft)
				take_current();
			check_and_send();
			page_refresh(ui_top());
		}
	} else if (cur >= R_ADDR && key == K_OK) {
		if (!draft)
			take_current();
		ip_start(cur == R_ADDR ? V_ADDR : cur == R_GW ? V_GW : V_DNS);
		page_refresh(ui_top());
	}
}

const struct page pg_net = { "set.net", FULL, { 0 }, net_count, net_row, net_key, net_help, 0, &ip_edit, 1 };

/* ---- Wi-Fi networks ------------------------------------------------------------------------------------------ */
static struct net_ap chosen;

static int wifi_count(const struct page *p)
{
	const struct net_ap *ap;
	int n = netd_scan(&ap);

	(void)p;
	return n < 0 ? 0 : n;
}

static void wifi_row(const void *page, int i, struct row *r)
{
	const struct net_ap *ap;
	const struct net_status *st = netd_status();
	int n = netd_scan(&ap);

	(void)page;
	if (i >= n)
		return;
	snprintf(r->label, sizeof(r->label), "%.95s", ap[i].ssid);
	snprintf(r->value, sizeof(r->value), "%s%d dBm%s", !strcmp(st->ssid, ap[i].ssid) ? "✓  " :
		 ap[i].saved ? "★  " : "", ap[i].rssi, ap[i].open ? "" : "  WPA");
}

static const char *wifi_help(const struct page *p, int i)
{
	const struct net_ap *ap;
	int n = netd_scan(&ap);

	(void)p, (void)i;
	return n < 0 ? T("net.scanning") : n ? NULL : T("net.no_networks");
}

static void join(const char *pass)
{
	char name[220], key[140], request[252];

	netd_quote(name, sizeof(name), chosen.ssid);
	if (pass) {
		netd_quote(key, sizeof(key), pass);
		snprintf(request, sizeof(request), "add %s %s", name, key);
	} else {
		snprintf(request, sizeof(request), "add %s", name);
	}
	say(request);
	{
		const unsigned char *s = (const unsigned char *)chosen.ssid;

		while (*s >= 32)
			s++;
		if (!*s) {	/* a new line in a name would end the command and start another */
			snprintf(request, sizeof(request), "connect %s", chosen.ssid);
			say(request);
		}
	}
	ui_toast(T("net.connecting"));
}

static void password_typed(const char *text)
{
	if (!text || !*text)
		return;
	if (strlen(text) < 8 || strlen(text) > 63) {
		ui_toast(T("net.short_password"));
		return;
	}
	join(text);
}

static void forget(int b)
{
	char request[24];

	if (b)
		return;
	snprintf(request, sizeof(request), "forget %d", chosen.saved);
	say(request);
	netd_start_scan();
	page_refresh(ui_top());
}

static void wifi_key(struct view *v, const struct page *p, int key, int cur)
{
	const struct net_ap *ap;
	int n = netd_scan(&ap);

	(void)p;
	if (key == K_GREEN) {
		netd_start_scan();
		page_refresh(v);
		return;
	}
	if (cur >= n)
		return;
	chosen = ap[cur];
	if (key == K_OK) {
		if (chosen.saved) {
			char request[120];

			snprintf(request, sizeof(request), "connect %d", chosen.saved);
			say(request);
			ui_toast(T("net.connecting"));
		} else if (chosen.open) {
			join(NULL);
		} else {
			ui_keyboard("net.password", "", 1, password_typed);
		}
	} else if (key == K_RED && chosen.saved) {
		ui_dialog("net.forget", chosen.ssid, "btn.delete", "btn.cancel", forget);
	}
}

const struct page pg_wifi = { "net.wifi", FULL, { "hint.forget", "hint.search" }, wifi_count, wifi_row, wifi_key,
			      wifi_help, 0 };

/* while one of the two pages shows: ask about once a second, and draw what changed */
void ui_net_tick(uint32_t now)
{
	static uint32_t asked;
	static const void *open_page;
	struct view *top = ui_top();
	const void *page = top && top->type == &page_view ? top->arg : NULL;
	char err[96];

	if (top && ui_is_toast(top)) {		/* the page is still there, under the message */
		netd_poll(err, sizeof(err));
		return;
	}
	if (page != &pg_net && page != &pg_wifi) {
		netd_poll(err, sizeof(err));
		open_page = page;
		return;
	}
	if (page != open_page) {		/* just opened, or back from the other one */
		ip_edit = 0;
		if (page == &pg_wifi) {
			netd_start_scan();
			page_refresh(top);
		}
		asked = 0;
		open_page = page;
	}
	if (!asked || now - asked >= 1000) {
		netd_say("status");
		asked = now ? now : 1;
	}
	if (netd_poll(err, sizeof(err))) {
		if (err[0])
			ui_toast(err);
		else
			page_refresh(top);
	}
}
