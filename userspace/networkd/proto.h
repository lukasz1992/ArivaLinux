/* proto.h: networkd's control socket and its line protocol (shared by networkd and the network client).
 *
 * A UNIX stream socket (NETD_SOCK, mode 0600: root only), up to 4 clients.  Text lines, '\n' terminated,
 * at most NETD_LINE_MAX bytes with the newline, in both directions.
 *   request:   WORD [ARG...]\n
 *   reply:     zero or more data lines "+ ...", then exactly one final line "ok ..." or "err ..."
 *   event:     "event ..." (only after "events on"; may come between the lines of a reply)
 * A final line "ok stream ..." means more lines follow on this connection (events) until it is closed: a generic
 * client keeps reading.  Clients need no knowledge of the commands: every request is one plain line.
 * Every request gets a final line, in order (a "scan" waits for the scan; later requests of that client wait too).
 * A request line longer than NETD_LINE_MAX: "err line too long", the rest up to '\n' is dropped.  An empty line:
 * "err empty".  A client that does not read its replies (socket buffer full) is disconnected.
 * Strings that may hold any byte (SSIDs) are quoted: "..." with \" \\ and \xHH for bytes outside 0x20..0x7E.
 * Changes are saved to /etc/networkd.conf (dhcp, static, iface, prefer, add, forget); connect/reconnect/disconnect are not.
 *
 * Requests:
 *   status                 + iface=wlan0|eth0|none  + state=off|down|scanning|connecting|dhcp|up  + mode=dhcp|static
 *                          + eth0=up|down|none (carrier)  [+ only=N (connect N)]  [Wi-Fi: + ssid="" bssid= chan= freq= security=
 *                          mfp=0|1 (management frame protection in use) rssi= (dBm, when up)]  + ip=A.B.C.D|none [+ mask= gw= dns=A,B lease_left=]   ok status
 *   scan                   + bssid=.. chan=N freq=MHz rssi=dBm sec=open|wpa2-psk|wpa3-sae|wpa3-transition|owe|other
 *                          (a WPA3 / OWE network is labelled even when this build cannot join it) saved=N|0 ssid="..."
 *                          (one per AP; a fresh scan when possible, else cfg80211's cache)   ok scan COUNT
 *   list                   + index=N sec=open|wpa2-psk|... usable=0|1 ssid="..."  (saved networks; no keys)   ok list COUNT
 *   connect [N|SSID]       (re)connect, only to saved network N (1..3) or SSID from now on; no argument: any
 *   reconnect              drop the link and start over (any saved network); also ends "disconnect"
 *   disconnect             drop the link and stay off (state=off) until connect/reconnect
 *   dhcp                   address by DHCP (applied now when the link is up)
 *   static IP MASK GW DNS [DNS2]   static address (GW 0.0.0.0: no default route)
 *   join SSID PASSPHRASE   a WPA2 / WPA3 network for this run only: RAM, nothing stored, the passphrase never printed;
 *                          takes a free saved slot or replaces the last one, then connects to it (SAE when the AP
 *                          offers it).  The passphrase is the last word (8..63 characters)
 *   iface auto|eth0|wlanN  interface choice (auto: by prefer; Wi-Fi: the adapter in use, else the lowest wlanN)
 *   prefer eth|wlan|none   auto: eth0 as soon as it has a cable / wlan0 when there / keep the working one
 *   add SSID [PASSPHRASE]  save a network (no passphrase: open; else WPA2-PSK, 8..63 characters); a saved SSID gets
 *                          the new key.  Either may be quoted "..." (\" \\ \xHH)          ok add N
 *   forget N|SSID          drop a saved network (the later ones move up)                   ok forget N
 *   reload                 read /etc/networkd.conf again (after an edit by hand), start over   ok reload
 *   events [on|off]        asynchronous events on this connection ("ok stream events"; off: "ok events off"):
 *                          event iface NAME|none   event link up|down   event state STATE
 *                          event wifi connected "SSID"   event wifi disconnected   event ip A.B.C.D|none
 *   version | help | quit
 */
#ifndef NETWORKD_PROTO_H
#define NETWORKD_PROTO_H

#ifndef NETD_SOCK
#define NETD_SOCK	"/run/networkd.sock"	/* override with -D on the build line (host tests) */
#endif
#define NETD_LINE_MAX	256			/* longest request or reply line, with the newline */
#define NETD_VERSION	"1"			/* protocol version ("version" reply) */

/* ../common/ctl.c */
#define CTL_LINE_MAX	NETD_LINE_MAX
#define CTL_MAX		4			/* clients at a time */
#define CTL_FMT_H	<stdio.h>
#define CTL_VFMT	vsnprintf		/* (the build makes it pfmt.c's) */

#endif
