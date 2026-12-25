/*
 * nl.c - netlink messages by hand (no libnl): a builder for one message in memory, and a
 * send/receive loop that waits for the ACK.  Shared by genl.c (wireguard) and netdev.c (rtnetlink).
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include "wgctl.h"

static uint32_t nl_seq;

int nlb_init(struct nlb *m, size_t cap, uint16_t type, uint16_t flags, const void *hdr, size_t hdrlen)
{
	struct nlmsghdr *h;

	memset(m, 0, sizeof(*m));
	m->b = calloc(1, cap);
	if (!m->b)
		return -ENOMEM;
	m->cap = cap;
	h = (struct nlmsghdr *)m->b;
	h->nlmsg_type = type;
	h->nlmsg_flags = (uint16_t)(NLM_F_REQUEST | flags);
	m->len = NLMSG_HDRLEN;
	if (hdrlen) {
		memcpy(m->b + m->len, hdr, hdrlen);
		m->len += NLMSG_ALIGN(hdrlen);
	}
	return 0;
}

void nlb_free(struct nlb *m)
{
	free(m->b);
	m->b = NULL;
}

void nlb_put(struct nlb *m, uint16_t type, const void *d, size_t len)
{
	struct nlattr *a;
	size_t tot = NLA_ALIGN(NLA_HDRLEN + len);

	if (m->err || m->len + tot > m->cap || len > 0xffff - NLA_HDRLEN) {
		m->err = 1;
		return;
	}
	a = (struct nlattr *)(m->b + m->len);
	a->nla_type = type;
	a->nla_len = (uint16_t)(NLA_HDRLEN + len);
	if (len)
		memcpy((uint8_t *)a + NLA_HDRLEN, d, len);
	m->len += tot;
}

void nlb_put_u8(struct nlb *m, uint16_t type, uint8_t v)  { nlb_put(m, type, &v, 1); }
void nlb_put_u16(struct nlb *m, uint16_t type, uint16_t v) { nlb_put(m, type, &v, 2); }
void nlb_put_u32(struct nlb *m, uint16_t type, uint32_t v) { nlb_put(m, type, &v, 4); }
void nlb_put_str(struct nlb *m, uint16_t type, const char *s) { nlb_put(m, type, s, strlen(s) + 1); }

/* nested attribute: returns its offset, to pass to nlb_nest_end() */
size_t nlb_nest(struct nlb *m, uint16_t type)
{
	size_t off = m->len;

	nlb_put(m, type | NLA_F_NESTED, NULL, 0);
	return off;
}

void nlb_nest_end(struct nlb *m, size_t off)
{
	struct nlattr *a;

	if (m->err)
		return;
	a = (struct nlattr *)(m->b + off);
	a->nla_len = (uint16_t)(m->len - off);
}

int nl_socket(int proto)
{
	struct sockaddr_nl sa;
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, proto);

	if (fd < 0)
		return -errno;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		int e = errno;

		close(fd);
		return -e;
	}
	return fd;
}

/* generic netlink: CTRL_CMD_GETFAMILY by name -> family id */
static int family_cb(const struct nlmsghdr *h, void *arg)
{
	const uint8_t *p = (const uint8_t *)NLMSG_DATA(h) + GENL_HDRLEN;
	const uint8_t *end = (const uint8_t *)h + h->nlmsg_len;

	while (p + NLA_HDRLEN <= end) {
		const struct nlattr *a = (const struct nlattr *)p;

		if (a->nla_len < NLA_HDRLEN)
			break;
		if (a->nla_type == CTRL_ATTR_FAMILY_ID && a->nla_len >= NLA_HDRLEN + 2)
			memcpy(arg, p + NLA_HDRLEN, 2);
		p += NLA_ALIGN(a->nla_len);
	}
	return 0;
}

int nl_family(int fd, const char *name, int *id)
{
	struct genlmsghdr g = { .cmd = CTRL_CMD_GETFAMILY, .version = 1 };
	struct nlb m;
	uint16_t fid = 0;
	int r;

	r = nlb_init(&m, 256, GENL_ID_CTRL, 0, &g, sizeof(g));
	if (r)
		return r;
	nlb_put_str(&m, CTRL_ATTR_FAMILY_NAME, name);
	r = nl_transact(fd, &m, family_cb, &fid);
	nlb_free(&m);
	if (r)
		return r;
	if (!fid)
		return -ENOENT;
	*id = fid;
	return 0;
}

/* send m, wait for the ACK (or the NLMSG_DONE of a dump); cb gets every reply message */
int nl_transact(int fd, struct nlb *m, int (*cb)(const struct nlmsghdr *h, void *arg), void *arg)
{
	static uint8_t rb[32768];
	struct nlmsghdr *h = (struct nlmsghdr *)m->b;
	struct sockaddr_nl sa;
	/* NLM_F_DUMP is ROOT|MATCH: test both bits (NLM_F_EXCL shares one of them) */
	int dump = (h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
	ssize_t n;

	if (m->err)
		return -ENOSPC;
	h->nlmsg_len = (uint32_t)m->len;
	h->nlmsg_seq = ++nl_seq;
	h->nlmsg_pid = 0;
	if (!dump)
		h->nlmsg_flags |= NLM_F_ACK;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	if (sendto(fd, m->b, m->len, 0, (struct sockaddr *)&sa, sizeof(sa)) < 0)
		return -errno;
	for (;;) {
		struct nlmsghdr *r;

		n = recv(fd, rb, sizeof(rb), 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		for (r = (struct nlmsghdr *)rb; NLMSG_OK(r, (unsigned)n); r = NLMSG_NEXT(r, n)) {
			if (r->nlmsg_seq != h->nlmsg_seq)
				continue;
			if (r->nlmsg_type == NLMSG_DONE)	/* a dump that failed half way says so here */
				return r->nlmsg_len >= NLMSG_LENGTH(sizeof(int)) ? *(int *)NLMSG_DATA(r) : 0;
			if (r->nlmsg_type == NLMSG_ERROR) {
				int e;

				if (r->nlmsg_len < NLMSG_LENGTH(sizeof(struct nlmsgerr)))
					return -EPROTO;
				e = ((struct nlmsgerr *)NLMSG_DATA(r))->error;

				if (e || !dump)
					return e;		/* negative errno, or 0 = ACK */
				continue;
			}
			if (cb && cb(r, arg))
				return -EINVAL;
		}
	}
}
