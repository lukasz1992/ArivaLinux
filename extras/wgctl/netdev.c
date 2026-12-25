/*
 * netdev.c - the interface and routes without ip(8): rtnetlink (create/delete the wireguard link),
 * ioctl (IPv4 address, netmask, MTU, IFF_UP, SIOCADDRT/SIOCDELRT), /proc/net/route, the resolver.
 */
#include <errno.h>
#include <netdb.h>
#include <net/if.h>
#include <net/route.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <linux/rtnetlink.h>
#include <linux/if_link.h>
#include "wgctl.h"

static void sa_in(struct sockaddr *sa, uint32_t addr)
{
	struct sockaddr_in *in = (struct sockaddr_in *)sa;

	memset(in, 0, sizeof(*in));
	in->sin_family = AF_INET;
	in->sin_addr.s_addr = addr;
}

static uint32_t plen_mask(uint8_t plen)
{
	return plen ? htonl(0xffffffffU << (32 - plen)) : 0;
}

/* rtnetlink RTM_NEWLINK / RTM_DELLINK of a "wireguard" link */
int link_create(const char *name)
{
	struct ifinfomsg ifi = { .ifi_family = AF_UNSPEC };
	struct nlb m;
	size_t lo;
	int fd, r;

	fd = nl_socket(NETLINK_ROUTE);
	if (fd < 0)
		return fd;
	r = nlb_init(&m, 512, RTM_NEWLINK, NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL, &ifi, sizeof(ifi));
	if (r)
		goto out;
	nlb_put_str(&m, IFLA_IFNAME, name);
	lo = nlb_nest(&m, IFLA_LINKINFO);
	nlb_put_str(&m, IFLA_INFO_KIND, "wireguard");
	nlb_nest_end(&m, lo);
	r = nl_transact(fd, &m, NULL, NULL);
	nlb_free(&m);
out:
	close(fd);
	return r;
}

int link_delete(const char *name)
{
	struct ifinfomsg ifi = { .ifi_family = AF_UNSPEC };
	struct nlb m;
	unsigned int idx = if_nametoindex(name);
	int fd, r;

	if (!idx)
		return -ENODEV;
	fd = nl_socket(NETLINK_ROUTE);
	if (fd < 0)
		return fd;
	ifi.ifi_index = (int)idx;
	r = nlb_init(&m, 256, RTM_DELLINK, NLM_F_ACK, &ifi, sizeof(ifi));
	if (!r) {
		r = nl_transact(fd, &m, NULL, NULL);
		nlb_free(&m);
	}
	close(fd);
	return r;
}

static int ifr_call(unsigned long req, struct ifreq *ifr)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	int r;

	if (fd < 0)
		return -errno;
	r = ioctl(fd, req, ifr) < 0 ? -errno : 0;
	close(fd);
	return r;
}

int if_set_addr(const char *name, uint32_t addr, uint8_t plen, int mtu)
{
	struct ifreq ifr;
	int r;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
	if (addr) {				/* addr 0: no Address line, the interface stays unnumbered */
		sa_in(&ifr.ifr_addr, addr);
		if ((r = ifr_call(SIOCSIFADDR, &ifr)))
			return r;
		sa_in(&ifr.ifr_netmask, plen_mask(plen));
		if ((r = ifr_call(SIOCSIFNETMASK, &ifr)))
			return r;
	}
	if (mtu > 0) {
		ifr.ifr_mtu = mtu;
		if ((r = ifr_call(SIOCSIFMTU, &ifr)))
			return r;
	}
	return 0;
}

int if_up(const char *name)
{
	struct ifreq ifr;
	int r;

	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", name);
	if ((r = ifr_call(SIOCGIFFLAGS, &ifr)))
		return r;
	ifr.ifr_flags |= IFF_UP;
	return ifr_call(SIOCSIFFLAGS, &ifr);
}

/* IPv4 route to dst/plen: via gw (0: none) on dev; add or delete */
int route_mod(int add, const char *dev, uint32_t dst, uint8_t plen, uint32_t gw)
{
	struct rtentry rt;
	int fd, r;

	memset(&rt, 0, sizeof(rt));
	sa_in(&rt.rt_dst, dst);
	sa_in(&rt.rt_genmask, plen_mask(plen));
	rt.rt_flags = RTF_UP;
	if (plen == 32)
		rt.rt_flags |= RTF_HOST;
	if (gw) {
		sa_in(&rt.rt_gateway, gw);
		rt.rt_flags |= RTF_GATEWAY;
	}
	rt.rt_dev = (char *)dev;
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	r = ioctl(fd, add ? SIOCADDRT : SIOCDELRT, &rt) < 0 ? -errno : 0;
	close(fd);
	return r;
}

/* the default route in /proc/net/route: its device and gateway (network order) */
int route_default(char *dev, size_t devlen, uint32_t *gw)
{
	FILE *f = fopen("/proc/net/route", "r");
	char line[256], ifn[32];
	unsigned int dst, gwa, flags, mask;
	int found = 0;

	if (!f)
		return -errno;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%31s %X %X %X %*d %*d %*d %X", ifn, &dst, &gwa, &flags, &mask) != 5)
			continue;
		if (dst == 0 && mask == 0 && (flags & RTF_UP) && gwa) {
			snprintf(dev, devlen, "%s", ifn);
			*gw = (uint32_t)gwa;	/* the raw value of the in_addr, as the kernel prints it */
			found = 1;
			break;
		}
	}
	fclose(f);
	return found ? 0 : -ENOENT;
}

/* "host" (IPv4 literal or a name) -> sockaddr_in with port */
int resolve_ipv4(const char *host, uint16_t port, struct sockaddr_in *out)
{
	struct addrinfo hints, *res = NULL;
	int r;

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	r = getaddrinfo(host, NULL, &hints, &res);
	if (r || !res)
		return -1;
	memcpy(out, res->ai_addr, sizeof(*out));
	out->sin_port = htons(port);
	freeaddrinfo(res);
	return 0;
}
