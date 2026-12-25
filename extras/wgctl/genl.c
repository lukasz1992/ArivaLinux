/*
 * genl.c - the wireguard generic netlink family: SET_DEVICE (configure) and GET_DEVICE (dump, for show).
 * Attribute numbers: wgctl.h (copied from the module's uapi).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <linux/genetlink.h>
#include "wgctl.h"

static int wg_open(int *fd, int *fam)
{
	int r;

	r = nl_socket(NETLINK_GENERIC);
	if (r < 0)
		return r;
	*fd = r;
	r = nl_family(*fd, WG_GENL_NAME, fam);
	if (r) {
		close(*fd);
		return r;
	}
	return 0;
}

/* SET_DEVICE: name, key, port, and the peers (each with its allowed IPs) */
int wg_set_device(const struct wg_dev *d)
{
	struct genlmsghdr g = { .cmd = WG_CMD_SET_DEVICE, .version = WG_GENL_VERSION };
	struct nlb m;
	size_t off, poff, aoff, eoff;
	int fd, fam, r, i, j;

	r = wg_open(&fd, &fam);
	if (r)
		return r;
	r = nlb_init(&m, 32768, (uint16_t)fam, 0, &g, sizeof(g));
	if (r) {
		close(fd);
		return r;
	}
	nlb_put_str(&m, WGDEVICE_A_IFNAME, d->name);
	if (d->has_priv)
		nlb_put(&m, WGDEVICE_A_PRIVATE_KEY, d->priv, WG_KEY_LEN);
	if (d->has_port)
		nlb_put_u16(&m, WGDEVICE_A_LISTEN_PORT, d->port);
	if (d->npeers) {
		off = nlb_nest(&m, WGDEVICE_A_PEERS);
		for (i = 0; i < d->npeers; i++) {
			const struct wg_peer *p = &d->peer[i];
			uint32_t flags = (p->remove ? WGPEER_F_REMOVE_ME : 0) |
					 (p->has_allowed ? WGPEER_F_REPLACE_ALLOWEDIPS : 0);

			poff = nlb_nest(&m, (uint16_t)(i + 1));	/* the peer list: index-typed nests */
			nlb_put(&m, WGPEER_A_PUBLIC_KEY, p->pub, WG_KEY_LEN);
			if (p->has_psk)
				nlb_put(&m, WGPEER_A_PRESHARED_KEY, p->psk, WG_KEY_LEN);
			nlb_put_u32(&m, WGPEER_A_FLAGS, flags);
			if (p->has_ep)
				nlb_put(&m, WGPEER_A_ENDPOINT, &p->ep, sizeof(p->ep));
			if (p->keepalive >= 0)
				nlb_put_u16(&m, WGPEER_A_PERSISTENT_KEEPALIVE_INTERVAL, (uint16_t)p->keepalive);
			if (p->has_allowed) {
				aoff = nlb_nest(&m, WGPEER_A_ALLOWEDIPS);
				for (j = 0; j < p->nallowed; j++) {
					eoff = nlb_nest(&m, (uint16_t)(j + 1));
					nlb_put_u16(&m, WGALLOWEDIP_A_FAMILY, AF_INET);
					nlb_put(&m, WGALLOWEDIP_A_IPADDR, &p->allowed[j].addr, 4);
					nlb_put_u8(&m, WGALLOWEDIP_A_CIDR_MASK, p->allowed[j].plen);
					nlb_nest_end(&m, eoff);
				}
				nlb_nest_end(&m, aoff);
			}
			nlb_nest_end(&m, poff);
		}
		nlb_nest_end(&m, off);
	}
	r = nl_transact(fd, &m, NULL, NULL);
	nlb_free(&m);
	close(fd);
	return r;
}

/* ---- show: GET_DEVICE dump, printed like wg show ---- */

struct pview {
	uint8_t pub[WG_KEY_LEN];
	int has_ep;
	struct sockaddr_in ep;
	int has_ka;
	uint16_t ka;
	int64_t hs_sec;
	uint64_t rx, tx;
	char allowed[1024];
	int nallowed;
};

typedef void (*attr_fn)(uint16_t type, const uint8_t *d, size_t dl, void *ctx);

static void attrs_each(const uint8_t *p, size_t n, attr_fn fn, void *ctx)
{
	while (n >= NLA_HDRLEN) {
		const struct nlattr *a = (const struct nlattr *)p;
		size_t tot = NLA_ALIGN(a->nla_len);

		if (a->nla_len < NLA_HDRLEN || a->nla_len > n)
			break;
		fn(a->nla_type & NLA_TYPE_MASK, p + NLA_HDRLEN, a->nla_len - NLA_HDRLEN, ctx);
		if (tot > n)
			break;
		p += tot;
		n -= tot;
	}
}

static void allowed_field(uint16_t type, const uint8_t *d, size_t dl, void *ctx)
{
	struct { uint16_t fam; uint8_t plen; struct in_addr a; } *f = ctx;

	switch (type) {
	case WGALLOWEDIP_A_FAMILY:
		if (dl == 2)
			memcpy(&f->fam, d, 2);
		break;
	case WGALLOWEDIP_A_IPADDR:
		if (dl == 4)
			memcpy(&f->a, d, 4);
		break;
	case WGALLOWEDIP_A_CIDR_MASK:
		if (dl == 1)
			f->plen = d[0];
		break;
	}
}

static void allowed_one(uint16_t type, const uint8_t *d, size_t dl, void *ctx)
{
	struct pview *v = ctx;
	struct in_addr a;
	char ip[INET_ADDRSTRLEN];
	struct { uint16_t fam; uint8_t plen; struct in_addr a; } f = { 0, 0, { 0 } };
	int l;

	(void)type;
	memset(&a, 0, sizeof(a));
	/* one entry: FAMILY u16, IPADDR 4 bytes, CIDR_MASK u8 */
	attrs_each(d, dl, allowed_field, &f);
	if (f.fam != AF_INET)
		return;
	inet_ntop(AF_INET, &f.a, ip, sizeof(ip));
	l = snprintf(v->allowed + strlen(v->allowed), sizeof(v->allowed) - strlen(v->allowed),
		     "%s%s/%u", v->nallowed ? ", " : "", ip, f.plen);
	if (l > 0)
		v->nallowed++;
}

static void peer_attr(uint16_t type, const uint8_t *d, size_t dl, void *ctx)
{
	struct pview *v = ctx;

	switch (type) {
	case WGPEER_A_PUBLIC_KEY:
		if (dl == WG_KEY_LEN)
			memcpy(v->pub, d, WG_KEY_LEN);
		break;
	case WGPEER_A_ENDPOINT:
		if (dl >= sizeof(struct sockaddr_in) && ((const struct sockaddr_in *)d)->sin_family == AF_INET) {
			memcpy(&v->ep, d, sizeof(v->ep));
			v->has_ep = 1;
		}
		break;
	case WGPEER_A_PERSISTENT_KEEPALIVE_INTERVAL:
		if (dl == 2) {
			memcpy(&v->ka, d, 2);
			v->has_ka = v->ka != 0;
		}
		break;
	case WGPEER_A_LAST_HANDSHAKE_TIME:
		if (dl >= 8)
			memcpy(&v->hs_sec, d, 8);
		break;
	case WGPEER_A_RX_BYTES:
		if (dl == 8)
			memcpy(&v->rx, d, 8);
		break;
	case WGPEER_A_TX_BYTES:
		if (dl == 8)
			memcpy(&v->tx, d, 8);
		break;
	case WGPEER_A_ALLOWEDIPS:
		/* nested list: each entry is one nest holding FAMILY/IPADDR/CIDR_MASK */
		{
			const uint8_t *p = d;
			size_t n = dl;

			while (n >= NLA_HDRLEN) {
				const struct nlattr *e = (const struct nlattr *)p;
				size_t tot = NLA_ALIGN(e->nla_len);

				if (e->nla_len < NLA_HDRLEN || e->nla_len > n)
					break;
				allowed_one(0, p + NLA_HDRLEN, e->nla_len - NLA_HDRLEN, v);
				if (tot > n)
					break;
				p += tot;
				n -= tot;
			}
		}
		break;
	}
}

static void print_peer(const struct pview *v)
{
	char ep[64] = "", pk[WG_KEY_B64 + 1];
	time_t now = time(NULL);

	key_encode(v->pub, pk);
	printf("peer: %s\n", pk);
	if (v->has_ep) {
		char ip[INET_ADDRSTRLEN];

		inet_ntop(AF_INET, &v->ep.sin_addr, ip, sizeof(ip));
		snprintf(ep, sizeof(ep), "%s:%u", ip, ntohs(v->ep.sin_port));
		printf("  endpoint: %s\n", ep);
	}
	if (v->nallowed)
		printf("  allowed ips: %s\n", v->allowed);
	if (v->hs_sec)
		printf("  latest handshake: %lld seconds ago\n", (long long)(now - v->hs_sec));
	else
		printf("  latest handshake: never\n");
	printf("  transfer: %llu B received, %llu B sent\n", (unsigned long long)v->rx, (unsigned long long)v->tx);
	if (v->has_ka)
		printf("  persistent keepalive: every %u seconds\n", v->ka);
}

struct dview {
	const char *filter;
	int shown;
};

static void peers_each(uint16_t type, const uint8_t *d, size_t dl, void *ctx)
{
	struct pview v;

	(void)type;
	(void)ctx;
	memset(&v, 0, sizeof(v));
	attrs_each(d, dl, peer_attr, &v);
	print_peer(&v);
}

struct devscan {
	char name[16];
	uint8_t pub[WG_KEY_LEN];
	int has_pub;
	int has_port;
	uint16_t port;
	const uint8_t *peers;
	size_t peers_len;
};

static void dev_attr(uint16_t type, const uint8_t *d, size_t dl, void *ctx)
{
	struct devscan *s = ctx;

	switch (type) {
	case WGDEVICE_A_IFNAME:
		snprintf(s->name, sizeof(s->name), "%.*s", (int)dl, (const char *)d);
		break;
	case WGDEVICE_A_PUBLIC_KEY:
		if (dl == WG_KEY_LEN) {
			memcpy(s->pub, d, WG_KEY_LEN);
			s->has_pub = 1;
		}
		break;
	case WGDEVICE_A_LISTEN_PORT:
		if (dl == 2) {
			memcpy(&s->port, d, 2);
			s->has_port = 1;
		}
		break;
	case WGDEVICE_A_PEERS:
		s->peers = d;
		s->peers_len = dl;
		break;
	}
}

static int dump_cb(const struct nlmsghdr *h, void *arg)
{
	struct dview *dv = arg;
	struct devscan s;
	char pk[WG_KEY_B64 + 1];
	const uint8_t *p = (const uint8_t *)NLMSG_DATA(h) + GENL_HDRLEN;
	size_t n;

	if (h->nlmsg_len < NLMSG_HDRLEN + GENL_HDRLEN)
		return 0;
	n = h->nlmsg_len - NLMSG_HDRLEN - GENL_HDRLEN;
	memset(&s, 0, sizeof(s));
	attrs_each(p, n, dev_attr, &s);
	if (dv->filter && strcmp(dv->filter, s.name))
		return 0;
	dv->shown++;
	printf("interface: %s\n", s.name);
	if (s.has_pub) {
		key_encode(s.pub, pk);
		printf("  public key: %s\n", pk);
	}
	if (s.has_port && s.port)
		printf("  listening port: %u\n", s.port);
	if (s.peers)
		attrs_each(s.peers, s.peers_len, peers_each, NULL);
	return 0;
}

int wg_show(const char *ifname)
{
	struct genlmsghdr g = { .cmd = WG_CMD_GET_DEVICE, .version = WG_GENL_VERSION };
	struct nlb m;
	struct dview dv = { ifname, 0 };
	int fd, fam, r;

	r = wg_open(&fd, &fam);
	if (r)
		return r;
	r = nlb_init(&m, 256, (uint16_t)fam, NLM_F_DUMP, &g, sizeof(g));
	if (r) {
		close(fd);
		return r;
	}
	/* the module answers a dump only with a device selector (EBADR without one): name it */
	if (ifname)
		nlb_put_str(&m, WGDEVICE_A_IFNAME, ifname);
	r = nl_transact(fd, &m, dump_cb, &dv);
	nlb_free(&m);
	close(fd);
	if (r)
		return r;
	if (ifname && !dv.shown)
		return -ENODEV;
	return 0;
}
