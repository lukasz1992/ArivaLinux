/* netd.c: see netd.h */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "netd.h"
#include "sock.h"

#ifndef NETD_SOCK
#define NETD_SOCK "/run/networkd.sock"
#endif

static struct sock sk = SOCK_INIT;
static struct net_status st, coming;
static struct net_ap ap[NETD_APS], found[NETD_APS];
static int nap, nfound, scanning;
static char refused[96];
static int news;

static const char *path(void)
{
#ifdef GFX_HOST
	const char *e = getenv("APP_NETD");

	return e ? e : "/nonexistent";
#else
	return NETD_SOCK;
#endif
}

int netd_say(const char *request)
{
	return sock_connect(&sk, path()) && sock_say(&sk, "%s", request);
}

int netd_start_scan(void)
{
	nfound = 0;
	if (!netd_say("scan"))
		return 0;
	scanning = 1;
	return 1;
}

void netd_quote(char *out, int n, const char *s)
{
	static const char hex[] = "0123456789abcdef";
	int o = 0;

	if (n < 3)
		return;
	out[o++] = '"';
	for (; *s && o + 6 < n; s++) {
		unsigned char c = *s;

		if (c == '"' || c == '\\') {
			out[o++] = '\\';
			out[o++] = c;
		} else if (c < 0x20 || c > 0x7E) {
			out[o++] = '\\';
			out[o++] = 'x';
			out[o++] = hex[c >> 4];
			out[o++] = hex[c & 15];
		} else {
			out[o++] = c;
		}
	}
	out[o++] = '"';
	out[o] = 0;
}

static int hexval(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* the value of " key=" in a data line: a word, or a quoted string; "" when it is not there */
static void value(const char *line, const char *key, char *out, int n)
{
	char find[16];
	const char *p;
	int o = 0, quoted;

	snprintf(find, sizeof(find), " %s=", key);
	p = strstr(line, find);
	out[0] = 0;
	if (!p)
		return;
	p += strlen(find);
	quoted = *p == '"';
	for (p += quoted; *p && (quoted ? *p != '"' : *p != ' ') && o + 1 < n; p++) {
		if (quoted && *p == '\\' && p[1] == 'x' && hexval(p[2]) >= 0 && hexval(p[3]) >= 0) {
			out[o++] = hexval(p[2]) << 4 | hexval(p[3]);
			p += 3;
		} else {
			if (quoted && *p == '\\' && p[1])
				p++;
			out[o++] = *p;
		}
	}
	out[o] = 0;
}

static void field(const char *line, const char *key, char *out, int n)
{
	char v[100];

	value(line, key, v, sizeof(v));
	if (v[0])
		snprintf(out, n, "%s", v);
}

static void scanned(const char *line)
{
	struct net_ap one;
	char v[24];
	int i;

	memset(&one, 0, sizeof(one));
	value(line, "ssid", one.ssid, sizeof(one.ssid));
	if (!one.ssid[0])
		return;
	value(line, "rssi", v, sizeof(v));
	one.rssi = atoi(v);
	value(line, "saved", v, sizeof(v));
	one.saved = atoi(v);			/* "N": 0 */
	value(line, "sec", v, sizeof(v));
	one.open = !strcmp(v, "open") || !strcmp(v, "owe");
	for (i = 0; i < nfound && strcmp(found[i].ssid, one.ssid); i++)
		;
	if (i < nfound) {			/* another access point of a network: the stronger one counts */
		if (found[i].rssi >= one.rssi)
			return;
		memmove(&found[i], &found[i + 1], (--nfound - i) * sizeof(found[0]));
	}
	for (i = 0; i < nfound && found[i].rssi >= one.rssi; i++)
		;
	if (i >= NETD_APS)
		return;
	if (nfound == NETD_APS)
		nfound--;
	memmove(&found[i + 1], &found[i], (nfound - i) * sizeof(found[0]));
	found[i] = one;
	nfound++;
}

static void line(const char *s)
{
	if (!strncmp(s, "+ bssid=", 8)) {
		scanned(s);
	} else if (!strncmp(s, "+ ", 2)) {
		const char *l = s + 1;		/* every field now has a space before it */

		field(l, "iface", coming.iface, sizeof(coming.iface));
		field(l, "state", coming.state, sizeof(coming.state));
		field(l, "mode", coming.mode, sizeof(coming.mode));
		field(l, "ssid", coming.ssid, sizeof(coming.ssid));
		field(l, "ip", coming.ip, sizeof(coming.ip));
		field(l, "mask", coming.mask, sizeof(coming.mask));
		field(l, "gw", coming.gw, sizeof(coming.gw));
		field(l, "dns", coming.dns, sizeof(coming.dns));
		if (strstr(l, " rssi=")) {
			char v[12];

			value(l, "rssi", v, sizeof(v));
			coming.rssi = atoi(v);
		}
	} else if (!strcmp(s, "ok status")) {
		coming.known = 1;
		if (memcmp(&st, &coming, sizeof(st))) {
			st = coming;
			news = 1;
		}
		memset(&coming, 0, sizeof(coming));
	} else if (!strncmp(s, "ok scan", 7)) {
		memcpy(ap, found, sizeof(ap));
		nap = nfound;
		scanning = 0;
		news = 1;
	} else if (!strncmp(s, "err ", 4)) {
		snprintf(refused, sizeof(refused), "%.95s", s + 4);
		scanning = 0;
		news = 1;
	}
}

int netd_poll(char *err, int n)
{
	int got;

	sock_read(&sk, line);
	if (sk.fd < 0)
		scanning = 0;
	snprintf(err, n, "%s", refused);
	refused[0] = 0;
	got = news;
	news = 0;
	return got;
}

const struct net_status *netd_status(void)
{
	return &st;
}

int netd_scan(const struct net_ap **out)
{
	*out = ap;
	return scanning ? -1 : nap;
}
