/*
 * conf.c - /etc/wireguard/IF.conf (the wg-quick format, the parts that matter here), up and down without ip,
 * and the arguments of "wgctl set".
 *
 * up:   PreUp, create the link, configure it (genl), address + MTU + IFF_UP (ioctl), routes, PostUp.
 * down: PreDown, delete the routes that up added outside the interface (the endpoint host routes), delete the
 *       link (its own routes go with it), PostDown.
 * Routes for AllowedIPs: each entry as a route through the interface.  0.0.0.0/0 is two routes, 0.0.0.0/1 and
 * 128.0.0.0/1, which win over the default route without replacing it; the endpoint of such a peer gets a host
 * route through the old default gateway first, so the encrypted packets keep their path.
 * Ignored with a warning (no resolvconf, no policy routing here): DNS, SaveConfig, FwMark, Table (other than off).
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "wgctl.h"

#define HOOKS		8
#define HOOK_LEN	256
enum { H_PREUP, H_POSTUP, H_PREDOWN, H_POSTDOWN, H_N };
static const char *hook_key[H_N] = { "PreUp", "PostUp", "PreDown", "PostDown" };

struct conf {
	struct wg_dev d;
	char hook[H_N][HOOKS][HOOK_LEN];
	int nhook[H_N];
};

static char *trim(char *s)
{
	char *e;

	while (isspace((unsigned char)*s))
		s++;
	e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1]))
		*--e = 0;
	return s;
}

static int valid_ifname(const char *n)
{
	size_t i, len = strlen(n);

	if (!len || len > 15 || !strcmp(n, ".") || !strcmp(n, ".."))
		return 0;
	for (i = 0; i < len; i++)	/* also goes into sh -c (%i of the hooks): a plain name only */
		if (!isalnum((unsigned char)n[i]) && n[i] != '_' && n[i] != '-' && n[i] != '.')
			return 0;
	return 1;
}

/* ---- parser (and the set arguments: the same syntax) ---- */

/* a decimal number 0..65535 with nothing after it, else -1 (so "abc" or "51820x" is an error, not 0) */
static long num16(const char *s)
{
	char *e;
	long v;

	if (!isdigit((unsigned char)*s))
		return -1;
	errno = 0;
	v = strtol(s, &e, 10);
	return errno || *e || v > 65535 ? -1 : v;
}

/* "HOST:PORT" (IPv4 literal or name): fills host (<256) and port */
static const char *endpoint_parse(const char *val, struct wg_peer *p)
{
	char *colon = strrchr(val, ':');
	unsigned long port;

	if (!colon || colon == val || strchr(val, '[') || strchr(val, ']') || colon - val >= (long)sizeof(p->ep_host))
		return "Endpoint: expected HOST:PORT (IPv4)";
	port = (unsigned long)num16(colon + 1);
	if (port < 1 || port > 65535)
		return "Endpoint: bad port";
	memcpy(p->ep_host, val, (size_t)(colon - val));
	p->ep_host[colon - val] = 0;
	p->ep_port = (uint16_t)port;
	return NULL;
}

/* one AllowedIPs token (IPv4 CIDR, host bits dropped); IPv6 tokens are skipped by the caller */
static const char *allowed_add(struct wg_peer *p, const char *tok)
{
	struct wg_allowed *a;
	uint8_t plen;
	uint32_t addr;

	if (cidr_parse(tok, &addr, &plen))
		return "AllowedIPs: not an IPv4 address/prefix";
	if (p->nallowed >= WG_MAX_ALLOWED)
		return "too many AllowedIPs";
	a = &p->allowed[p->nallowed++];
	a->plen = plen;
	a->addr = plen ? (addr & htonl(0xffffffffU << (32 - plen))) : 0;
	return NULL;
}

/* comma-separated list: each token through fn; returns the first error */
static const char *list_each(char *val, struct wg_peer *p, int v6_warn_ln, const char *path)
{
	char *tok, *save = NULL, buf[1024];
	const char *err;

	snprintf(buf, sizeof(buf), "%s", val);
	for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		tok = trim(tok);
		if (!*tok)
			continue;
		if (strchr(tok, ':')) {
			if (v6_warn_ln)
				warn("%s:%d: IPv6 AllowedIPs entry ignored (no IPv6 in this kernel)", path, v6_warn_ln);
			continue;
		}
		err = allowed_add(p, tok);
		if (err)
			return err;
	}
	return NULL;
}

static void conf_err(const char *path, int ln, const char *msg)
{
	die("%s:%d: %s", path, ln, msg);
}

static int hook_index(const char *key)
{
	int i;

	for (i = 0; i < H_N; i++)
		if (!strcasecmp(key, hook_key[i]))
			return i;
	return -1;
}

static void iface_key(struct conf *c, const char *path, int ln, const char *key, char *val)
{
	struct wg_dev *d = &c->d;
	int h = hook_index(key);

	if (h >= 0) {
		if (c->nhook[h] >= HOOKS)
			conf_err(path, ln, "too many hooks");
		if (strlen(val) >= HOOK_LEN)
			conf_err(path, ln, "hook too long (PreUp/PostUp/PreDown/PostDown: 255 characters at most)");
		strcpy(c->hook[h][c->nhook[h]++], val);
	} else if (!strcasecmp(key, "PrivateKey")) {
		if (key_decode(val, d->priv))
			conf_err(path, ln, "PrivateKey: not a key");
		d->has_priv = 1;
	} else if (!strcasecmp(key, "ListenPort")) {
		long v = num16(val);

		if (v < 1 || v > 65535)
			conf_err(path, ln, "ListenPort: out of range");
		d->has_port = 1;
		d->port = (uint16_t)v;
	} else if (!strcasecmp(key, "Address")) {
		char *tok, *save = NULL, buf[256];

		snprintf(buf, sizeof(buf), "%s", val);
		for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
			tok = trim(tok);
			if (strchr(tok, ':')) {
				warn("%s:%d: IPv6 Address ignored (no IPv6 in this kernel)", path, ln);
				continue;
			}
			if (d->has_addr)
				conf_err(path, ln, "more than one IPv4 Address");
			if (cidr_parse(tok, &d->addr, &d->plen))
				conf_err(path, ln, "Address: not an IPv4 address/prefix");
			d->has_addr = 1;
		}
	} else if (!strcasecmp(key, "MTU")) {
		long v = num16(val);

		if (v < 576 || v > 65535)
			conf_err(path, ln, "MTU: out of range");
		d->mtu = (int)v;
	} else if (!strcasecmp(key, "Table")) {
		if (!strcasecmp(val, "off"))
			d->no_routes = 1;
		else
			warn("%s:%d: Table ignored (routes go in the main table)", path, ln);
	} else if (!strcasecmp(key, "DNS") || !strcasecmp(key, "SaveConfig") || !strcasecmp(key, "FwMark")) {
		warn("%s:%d: %s ignored", path, ln, key);
	} else {
		conf_err(path, ln, "unknown [Interface] key");
	}
}

static void peer_key(struct wg_peer *p, const char *path, int ln, const char *key, char *val)
{
	if (!strcasecmp(key, "PublicKey")) {
		if (key_decode(val, p->pub))
			conf_err(path, ln, "PublicKey: not a key");
		p->has_pub = 1;
	} else if (!strcasecmp(key, "PresharedKey")) {
		if (key_decode(val, p->psk))
			conf_err(path, ln, "PresharedKey: not a key");
		p->has_psk = 1;
	} else if (!strcasecmp(key, "AllowedIPs")) {
		const char *err;

		p->has_allowed = 1;
		err = list_each(val, p, ln, path);
		if (err)
			conf_err(path, ln, err);
	} else if (!strcasecmp(key, "Endpoint")) {
		const char *err = endpoint_parse(val, p);

		if (err)
			conf_err(path, ln, err);
	} else if (!strcasecmp(key, "PersistentKeepalive")) {
		if (!strcasecmp(val, "off"))
			p->keepalive = 0;
		else {
			long v = num16(val);

			if (v < 0 || v > 65535)
				conf_err(path, ln, "PersistentKeepalive: out of range");
			p->keepalive = (int)v;
		}
	} else {
		conf_err(path, ln, "unknown [Peer] key");
	}
}

/* parse a config file into c (errors: die with file:line); -ENOENT when it does not exist */
static int parse_conf(const char *path, struct conf *c)
{
	FILE *f = fopen(path, "r");
	char line[1024];
	int ln = 0, sec = 0;
	struct wg_dev *d = &c->d;

	if (!f)
		return -errno;
	while (fgets(line, sizeof(line), f)) {
		char *s, *eq, *key, *val, *q;

		ln++;
		if (!strchr(line, '\n') && !feof(f))
			conf_err(path, ln, "line too long");
		s = trim(line);
		if (!*s || *s == '#' || *s == ';')
			continue;
		if (*s == '[') {
			if (!strcasecmp(s, "[Interface]")) {
				sec = 1;
			} else if (!strcasecmp(s, "[Peer]")) {
				if (d->npeers >= WG_MAX_PEERS)
					conf_err(path, ln, "too many peers");
				sec = 2;
				d->peer[d->npeers].keepalive = -1;
				d->npeers++;
			} else {
				conf_err(path, ln, "unknown section");
			}
			continue;
		}
		eq = strchr(s, '=');
		if (!eq)
			conf_err(path, ln, "expected Key = Value");
		*eq = 0;
		key = trim(s);
		val = trim(eq + 1);
		if (!sec)
			conf_err(path, ln, "key outside [Interface] / [Peer]");
		if (hook_index(key) < 0)			/* hooks are shell lines: no comment stripping */
			for (q = val; *q; q++)
				if (*q == '#' || *q == ';') {
					*q = 0;
					val = trim(val);
					break;
				}
		if (sec == 1)
			iface_key(c, path, ln, key, val);
		else
			peer_key(&d->peer[d->npeers - 1], path, ln, key, val);
	}
	fclose(f);
	return 0;
}

static struct conf *conf_new(void)
{
	struct conf *c = calloc(1, sizeof(*c));

	if (!c)
		die("out of memory");
	return c;
}

/* keys (private, preshared) do not stay in freed memory */
static void conf_free(struct conf *c)
{
	explicit_bzero(c, sizeof(*c));
	free(c);
}

/* hooks: %i is the interface name; PreUp/PreDown failures stop the command, the others are warnings */
static void run_hooks(const struct conf *c, int which, const char *ifname)
{
	int i;

	for (i = 0; i < c->nhook[which]; i++) {
		const char *s = c->hook[which][i];
		char cmd[2 * HOOK_LEN];
		size_t n = 0, ilen = strlen(ifname);
		int rc;

		/* HOOK_LEN-1 characters, each %i (2) becomes at most 15: always fits in 2*HOOK_LEN, checked anyway */
		for (; *s; s++) {
			if (s[0] == '%' && s[1] == 'i') {
				if (n + ilen >= sizeof(cmd))
					die("%s: command too long", hook_key[which]);
				memcpy(cmd + n, ifname, ilen);
				n += ilen;
				s++;
			} else {
				if (n + 1 >= sizeof(cmd))
					die("%s: command too long", hook_key[which]);
				cmd[n++] = *s;
			}
		}
		cmd[n] = 0;
		rc = system(cmd);
		if (rc == -1 || !WIFEXITED(rc) || WEXITSTATUS(rc)) {
			int code = rc == -1 ? -1 : WIFEXITED(rc) ? WEXITSTATUS(rc) : 128 + WTERMSIG(rc);

			if (which == H_PREUP)
				die("%s failed (%d): %s", hook_key[which], code, cmd);
			warn("%s failed (%d): %s", hook_key[which], code, cmd);
		}
	}
}

static void resolve_peers(struct wg_dev *d)
{
	int i;

	for (i = 0; i < d->npeers; i++) {
		struct wg_peer *p = &d->peer[i];

		if (!p->ep_host[0])
			continue;
		if (resolve_ipv4(p->ep_host, p->ep_port, &p->ep))
			die("cannot resolve endpoint %s (IPv4)", p->ep_host);
		p->has_ep = 1;
	}
}

static void check_complete(const struct conf *c, const char *path)
{
	int i;

	if (!c->d.has_priv)
		die("%s: no PrivateKey in [Interface]", path);
	for (i = 0; i < c->d.npeers; i++)
		if (!c->d.peer[i].has_pub)
			die("%s: [Peer] %d has no PublicKey", path, i + 1);
}

/* ---- routes and the state file of the endpoint host routes ---- */

static void state_path(const char *ifname, char *buf, size_t len)
{
	snprintf(buf, len, "%s/%s.routes", WG_STATE_DIR, ifname);
}

static void endpoint_route(const struct wg_peer *p, const char *ifname, FILE *state)
{
	char dev[16], dst[INET_ADDRSTRLEN], gws[INET_ADDRSTRLEN];
	struct in_addr gwa;
	uint32_t gw;
	int r;

	if (route_default(dev, sizeof(dev), &gw)) {
		warn("no default route: no host route for the endpoint of a 0.0.0.0/0 peer");
		return;
	}
	if (!strcmp(dev, ifname))
		return;
	r = route_mod(1, dev, p->ep.sin_addr.s_addr, 32, gw);
	if (r && r != -EEXIST) {	/* EEXIST: left over from an earlier run, recorded so down removes it */
		warn("host route to the endpoint: %s", strerror(-r));
		return;
	}
	gwa.s_addr = gw;
	inet_ntop(AF_INET, &p->ep.sin_addr, dst, sizeof(dst));
	inet_ntop(AF_INET, &gwa, gws, sizeof(gws));
	if (state)
		fprintf(state, "%s %s %s\n", dst, gws, dev);
}

static void add_routes(const struct wg_dev *d, const char *ifname)
{
	char path[256];
	FILE *state;
	int i, j;

	mkdir(WG_STATE_DIR, 0700);
	state_path(ifname, path, sizeof(path));
	state = fopen(path, "a");	/* "a": entries of an earlier up that was not taken down are kept */
	if (!state)
		warn("%s: %s (endpoint host routes stay after down)", path, strerror(errno));
	for (i = 0; i < d->npeers; i++) {
		const struct wg_peer *p = &d->peer[i];

		for (j = 0; j < p->nallowed; j++) {
			const struct wg_allowed *a = &p->allowed[j];
			int r;

			if (a->plen == 0) {
				uint32_t half1 = 0, half2 = htonl(0x80000000U);

				if (p->has_ep)
					endpoint_route(p, ifname, state);
				r = route_mod(1, ifname, half1, 1, 0);
				if (r)
					warn("route 0.0.0.0/1: %s", strerror(-r));
				r = route_mod(1, ifname, half2, 1, 0);
				if (r)
					warn("route 128.0.0.0/1: %s", strerror(-r));
			} else {
				r = route_mod(1, ifname, a->addr, a->plen, 0);
				if (r)
					warn("route %u prefix: %s", a->plen, strerror(-r));
			}
		}
	}
	if (state)
		fclose(state);
}

static void del_state_routes(const char *ifname)
{
	char path[256], line[128], dst[64], gws[64], dev[32];
	FILE *f;
	struct in_addr d, g;

	state_path(ifname, path, sizeof(path));
	f = fopen(path, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%63s %63s %31s", dst, gws, dev) != 3)
			continue;
		if (inet_pton(AF_INET, dst, &d) == 1 && inet_pton(AF_INET, gws, &g) == 1) {
			int r = route_mod(0, dev, d.s_addr, 32, g.s_addr);

			if (r)
				warn("remove host route %s: %s", dst, strerror(-r));
		}
	}
	fclose(f);
	unlink(path);
}

/* ---- up / down ---- */

int conf_up(const char *ifname)
{
	struct conf *c = conf_new();
	char path[256];
	int r;

	if (!valid_ifname(ifname))
		die("bad interface name: %s", ifname);
	snprintf(path, sizeof(path), "%s/%s.conf", WG_CONF_DIR, ifname);
	snprintf(c->d.name, sizeof(c->d.name), "%s", ifname);
	r = parse_conf(path, c);
	if (r)
		die("%s: %s", path, strerror(-r));
	check_complete(c, path);
	resolve_peers(&c->d);
	run_hooks(c, H_PREUP, ifname);

	r = link_create(ifname);
	if (r)
		die("cannot create %s: %s", ifname, strerror(-r));
	r = wg_set_device(&c->d);
	if (r) {
		link_delete(ifname);
		die("configuring %s: %s", ifname, strerror(-r));
	}
	r = if_set_addr(ifname, c->d.has_addr ? c->d.addr : 0, c->d.plen, c->d.mtu ? c->d.mtu : WG_MTU_DEFAULT);
	if (!r)
		r = if_up(ifname);
	if (r) {
		link_delete(ifname);
		die("address / up of %s: %s", ifname, strerror(-r));
	}
	if (!c->d.no_routes)
		add_routes(&c->d, ifname);
	run_hooks(c, H_POSTUP, ifname);
	conf_free(c);
	return 0;
}

int conf_down(const char *ifname)
{
	struct conf *c = conf_new();
	char path[256];
	int r, have = 1;

	if (!valid_ifname(ifname))
		die("bad interface name: %s", ifname);
	snprintf(path, sizeof(path), "%s/%s.conf", WG_CONF_DIR, ifname);
	snprintf(c->d.name, sizeof(c->d.name), "%s", ifname);
	r = parse_conf(path, c);
	if (r) {		/* no hooks to run; the link still goes */
		if (r != -ENOENT)
			warn("%s: %s: hooks skipped", path, strerror(-r));
		have = 0;
	}
	if (have)
		run_hooks(c, H_PREDOWN, ifname);
	del_state_routes(ifname);
	r = link_delete(ifname);
	if (r)
		die("%s: %s", ifname, r == -ENODEV ? "no such interface" : strerror(-r));
	if (have)
		run_hooks(c, H_POSTDOWN, ifname);
	conf_free(c);
	return 0;
}

/* "wgctl parse FILE": check a config without touching the system */
int conf_parse_print(const char *path)
{
	struct conf *c = conf_new();
	int i, j;
	char pk[WG_KEY_B64 + 1];
	int r;

	r = parse_conf(path, c);
	if (r)
		die("%s: %s", path, strerror(-r));
	check_complete(c, path);
	printf("interface: PrivateKey present, ListenPort %s, MTU %d%s\n",
	       c->d.has_port ? "set" : "random", c->d.mtu ? c->d.mtu : WG_MTU_DEFAULT,
	       c->d.no_routes ? ", Table=off" : "");
	if (c->d.has_addr) {
		char ip[INET_ADDRSTRLEN];

		inet_ntop(AF_INET, &c->d.addr, ip, sizeof(ip));
		printf("  address: %s/%u\n", ip, c->d.plen);
	}
	for (i = 0; i < H_N; i++)
		if (c->nhook[i])
			printf("  %s: %d\n", hook_key[i], c->nhook[i]);
	for (i = 0; i < c->d.npeers; i++) {
		const struct wg_peer *p = &c->d.peer[i];
		char ip[INET_ADDRSTRLEN] = "";

		key_encode(p->pub, pk);
		printf("peer: %s%s\n", pk, p->has_psk ? " (preshared)" : "");
		if (p->ep_host[0])
			printf("  endpoint: %s:%u\n", p->ep_host, p->ep_port);
		for (j = 0; j < p->nallowed; j++) {
			struct in_addr a;

			a.s_addr = p->allowed[j].addr;
			inet_ntop(AF_INET, &a, ip, sizeof(ip));
			printf("  allowed: %s/%u\n", ip, p->allowed[j].plen);
		}
		if (p->keepalive > 0)
			printf("  keepalive: %d\n", p->keepalive);
	}
	conf_free(c);
	return 0;
}

/* ---- wgctl set IF [private-key FILE] [listen-port N] [peer KEY [preshared-key FILE] [endpoint H:P]
 *                    [allowed-ips CIDR,...] [persistent-keepalive N] [remove]]... ---- */

int conf_set(int argc, char **argv)
{
	struct wg_dev *d;
	struct wg_peer *cur = NULL;
	int i, r;

	if (argc < 3)
		die("set: needs an interface name");
	if (!valid_ifname(argv[2]))
		die("bad interface name: %s", argv[2]);
	d = calloc(1, sizeof(*d));
	if (!d)
		die("out of memory");
	snprintf(d->name, sizeof(d->name), "%s", argv[2]);

#define NEED(n) do { if (i + (n) >= argc) die("set: %s needs an argument", argv[i]); } while (0)
#define PEER_ONLY() do { if (!cur) die("set: %s is only valid after peer KEY", argv[i]); } while (0)
	for (i = 3; i < argc; i++) {
		if (!strcmp(argv[i], "private-key")) {
			NEED(1);
			if (read_key_file(argv[++i], d->priv))
				die("private-key: %s is not a key file", argv[i]);
			d->has_priv = 1;
		} else if (!strcmp(argv[i], "listen-port")) {
			long v;

			NEED(1);
			v = num16(argv[++i]);
			if (v < 1 || v > 65535)
				die("listen-port: out of range");
			d->has_port = 1;
			d->port = (uint16_t)v;
		} else if (!strcmp(argv[i], "peer")) {
			NEED(1);
			if (d->npeers >= WG_MAX_PEERS)
				die("too many peers");
			cur = &d->peer[d->npeers++];
			cur->keepalive = -1;
			if (key_decode(argv[++i], cur->pub))
				die("peer: not a public key");
			cur->has_pub = 1;
		} else if (!strcmp(argv[i], "preshared-key")) {
			PEER_ONLY();
			NEED(1);
			if (read_key_file(argv[++i], cur->psk))
				die("preshared-key: %s is not a key file", argv[i]);
			cur->has_psk = 1;
		} else if (!strcmp(argv[i], "endpoint")) {
			const char *err;

			PEER_ONLY();
			NEED(1);
			err = endpoint_parse(argv[++i], cur);
			if (err)
				die("%s", err);
		} else if (!strcmp(argv[i], "allowed-ips")) {
			const char *err;

			PEER_ONLY();
			NEED(1);
			cur->has_allowed = 1;
			cur->nallowed = 0;
			err = list_each(argv[++i], cur, 0, NULL);
			if (err)
				die("%s", err);
		} else if (!strcmp(argv[i], "persistent-keepalive")) {
			long v;

			PEER_ONLY();
			NEED(1);
			i++;
			v = !strcmp(argv[i], "off") ? 0 : num16(argv[i]);
			if (v < 0 || v > 65535)
				die("persistent-keepalive: out of range");
			cur->keepalive = (int)v;
		} else if (!strcmp(argv[i], "remove")) {
			PEER_ONLY();
			cur->remove = 1;
		} else {
			die("set: unknown argument %s", argv[i]);
		}
	}
#undef NEED
#undef PEER_ONLY
	resolve_peers(d);
	r = wg_set_device(d);
	if (r)
		die("set %s: %s", d->name, r == -ENODEV ? "no such interface" : strerror(-r));
	explicit_bzero(d, sizeof(*d));
	free(d);
	return 0;
}
