/* wgctl.h - WireGuard without wg, wg-quick and ip: shared types and prototypes (IPv4 only) */
#ifndef WGCTL_H
#define WGCTL_H
#include <stddef.h>
#include <stdint.h>
#include <netinet/in.h>
#include <linux/netlink.h>

#define WG_KEY_LEN		32
#define WG_KEY_B64		44	/* base64 of a key, no NUL */
#define WG_MAX_PEERS		16
#define WG_MAX_ALLOWED		32
#define WG_MTU_DEFAULT		1420
#define WG_CONF_DIR		"/etc/wireguard"
#define WG_STATE_DIR		"/run/wgctl"

/* uapi of the wireguard module (wireguard-linux-compat 1.0.20220627, src/uapi/wireguard.h): copied, not included */
#define WG_GENL_NAME		"wireguard"
#define WG_GENL_VERSION		1
enum { WG_CMD_GET_DEVICE, WG_CMD_SET_DEVICE };
enum {
	WGDEVICE_A_UNSPEC, WGDEVICE_A_IFINDEX, WGDEVICE_A_IFNAME, WGDEVICE_A_PRIVATE_KEY,
	WGDEVICE_A_PUBLIC_KEY, WGDEVICE_A_FLAGS, WGDEVICE_A_LISTEN_PORT, WGDEVICE_A_FWMARK,
	WGDEVICE_A_PEERS
};
enum {
	WGPEER_A_UNSPEC, WGPEER_A_PUBLIC_KEY, WGPEER_A_PRESHARED_KEY, WGPEER_A_FLAGS,
	WGPEER_A_ENDPOINT, WGPEER_A_PERSISTENT_KEEPALIVE_INTERVAL, WGPEER_A_LAST_HANDSHAKE_TIME,
	WGPEER_A_RX_BYTES, WGPEER_A_TX_BYTES, WGPEER_A_ALLOWEDIPS, WGPEER_A_PROTOCOL_VERSION
};
enum { WGALLOWEDIP_A_UNSPEC, WGALLOWEDIP_A_FAMILY, WGALLOWEDIP_A_IPADDR, WGALLOWEDIP_A_CIDR_MASK };
#define WGPEER_F_REMOVE_ME		(1U << 0)
#define WGPEER_F_REPLACE_ALLOWEDIPS	(1U << 1)

struct wg_allowed {
	uint32_t addr;			/* network order */
	uint8_t plen;
};

struct wg_peer {
	int has_pub;
	uint8_t pub[WG_KEY_LEN];
	int has_psk;
	uint8_t psk[WG_KEY_LEN];
	int keepalive;			/* -1: not given; 0: off */
	char ep_host[256];		/* from the config or the command line; resolved into ep */
	uint16_t ep_port;
	int has_ep;
	struct sockaddr_in ep;
	int remove;
	int has_allowed;		/* AllowedIPs / allowed-ips given (also when empty) */
	int nallowed;
	struct wg_allowed allowed[WG_MAX_ALLOWED];
};

struct wg_dev {
	char name[16];			/* IFNAMSIZ */
	int has_priv;
	uint8_t priv[WG_KEY_LEN];
	int has_port;
	uint16_t port;
	int has_addr;			/* [Interface] Address (up only) */
	uint32_t addr;
	uint8_t plen;
	int mtu;			/* up only */
	int no_routes;			/* Table = off */
	int npeers;
	struct wg_peer peer[WG_MAX_PEERS];
};

/* nl.c: netlink messages built in memory, sent with an ACK wait */
struct nlb {
	uint8_t *b;
	size_t len, cap;
	int err;			/* sticky: the builder ran out of room */
};
int nlb_init(struct nlb *m, size_t cap, uint16_t type, uint16_t flags, const void *hdr, size_t hdrlen);
void nlb_put(struct nlb *m, uint16_t type, const void *d, size_t len);
void nlb_put_u8(struct nlb *m, uint16_t type, uint8_t v);
void nlb_put_u16(struct nlb *m, uint16_t type, uint16_t v);
void nlb_put_u32(struct nlb *m, uint16_t type, uint32_t v);
void nlb_put_str(struct nlb *m, uint16_t type, const char *s);
size_t nlb_nest(struct nlb *m, uint16_t type);
void nlb_nest_end(struct nlb *m, size_t off);
void nlb_free(struct nlb *m);
int nl_socket(int proto);
int nl_family(int fd, const char *name, int *id);
/* send m; cb (may be NULL) gets every reply message; returns 0 or -errno (ACK) */
int nl_transact(int fd, struct nlb *m, int (*cb)(const struct nlmsghdr *h, void *arg), void *arg);

/* genl.c: the wireguard family */
int wg_set_device(const struct wg_dev *d);
int wg_show(const char *ifname);

/* netdev.c: link, address, MTU, flags, IPv4 routes (ioctl/rtnetlink), resolver */
int link_create(const char *name);
int link_delete(const char *name);
int if_set_addr(const char *name, uint32_t addr, uint8_t plen, int mtu);
int if_up(const char *name);
int route_mod(int add, const char *dev, uint32_t dst, uint8_t plen, uint32_t gw);
int route_default(char *dev, size_t devlen, uint32_t *gw);
int resolve_ipv4(const char *host, uint16_t port, struct sockaddr_in *out);

/* conf.c: /etc/wireguard/IF.conf, up/down, set arguments */
int conf_up(const char *ifname);
int conf_down(const char *ifname);
int conf_parse_print(const char *path);
int conf_set(int argc, char **argv);

/* main.c: keys (base64 of 32 bytes), cidr */
void key_encode(const uint8_t k[WG_KEY_LEN], char out[WG_KEY_B64 + 1]);
int key_decode(const char *s, uint8_t k[WG_KEY_LEN]);
int cidr_parse(const char *s, uint32_t *addr, uint8_t *plen);
int read_key_file(const char *path, uint8_t k[WG_KEY_LEN]);
void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
void warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
