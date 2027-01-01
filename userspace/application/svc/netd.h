/* netd.h: the network, asked of networkd (userspace/networkd/proto.h).  Nothing waits: netd_poll() reads what has
 * come.  The PC build connects to APP_NETD. */
#ifndef APPLICATION_NETD_H
#define APPLICATION_NETD_H

#define NETD_APS	32

struct net_status {
	int known;					/* a status has arrived */
	char iface[16], state[12], mode[8], ssid[100];	/* ssid: UTF-8 */
	char ip[20], mask[20], gw[20], dns[40];
	int rssi;
};
struct net_ap {
	char ssid[100];
	int rssi, saved, open;				/* saved: its number, 0 */
};

int netd_say(const char *request);		/* 0: networkd cannot be reached */
/* 1: the status or the list of networks is new; err: a request refused (its text), else "" */
int netd_poll(char *err, int n);
const struct net_status *netd_status(void);
int netd_scan(const struct net_ap **ap);	/* the last scan's networks, strongest first; -1: under way */
int netd_start_scan(void);
void netd_quote(char *out, int n, const char *s);	/* "..." as the protocol takes it */

#endif
