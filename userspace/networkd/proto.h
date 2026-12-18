/* proto.h: networkd's control socket and its line protocol (shared by networkd and the network client).
 *
 * A UNIX stream socket (NETD_SOCK, mode 0600: root only), up to 4 clients.  Text lines, '\n' terminated,
 * at most NETD_LINE_MAX bytes with the newline, in both directions.
 *   request:   WORD [ARG...]\n
 *   reply:     zero or more data lines "+ ...", then exactly one final line "ok ..." or "err ..."
 *   event:     "event ..." (only after "events on"; may come between the lines of a reply)
 * A final line "ok stream ..." means more lines follow on this connection (events) until it is closed: a generic
 * client keeps reading.  Clients need no knowledge of the commands (network.c only relays lines).
 * Every request gets a final line, in order (a "scan" waits for the scan; later requests of that client wait too).
 * A request line longer than NETD_LINE_MAX: "err line too long", the rest up to '\n' is dropped.  An empty line:
 * "err empty".  A client that does not read its replies (socket buffer full) is disconnected.
 * Strings that may hold any byte (SSIDs) are quoted: "..." with \" \\ and \xHH for bytes outside 0x20..0x7E.
 * Changes are in RAM only (nothing is written to flash); a restart of networkd reloads the receiver's settings.
 *
 * Requests:
 *   status                 + iface=wlan0|eth0|none  + state=off|down|scanning|connecting|dhcp|up  + mode=dhcp|static
 *                          + eth0=up|down|none (carrier)  [+ prefer=N]  [Wi-Fi: + ssid="" bssid= chan= freq= security=
 *                          mfp=0|1 (management frame protection in use) rssi= (dBm, when up)]  + ip=A.B.C.D|none [+ mask= gw= dns=A,B lease_left=]   ok status
 *   scan                   + bssid=.. chan=N freq=MHz rssi=dBm sec=open|wpa2-psk|wpa3-sae|wpa3-transition|owe|other
 *                          saved=N|0 ssid="..." (one per AP; a WPA3 / OWE network is labelled even when this build cannot join it; a fresh scan when possible, else cfg80211's cache)   ok scan COUNT
 *   list                   + index=N sec=open|wpa2-psk|... usable=0|1 ssid="..."  (saved networks; no keys)   ok list COUNT
 *   connect [N|SSID]       (re)connect, only to saved network N (1..3) or SSID from now on; no argument: any
 *   join SSID PASSPHRASE   a WPA2 / WPA3 network for this run only: RAM, nothing stored, the passphrase never printed;
 *                          takes a free saved slot or replaces the last one, then connects to it (SAE when the AP
 *                          offers it).  The passphrase is the last word (8..63 characters); a restart of networkd
 *                          brings the stored networks back
 *   reconnect              drop the link and start over (any saved network); also ends "disconnect"
 *   disconnect             drop the link and stay off (state=off) until connect/reconnect
 *   dhcp                   address by DHCP (applied now when the link is up)
 *   static IP MASK GW DNS [DNS2]   static address (GW 0.0.0.0: no default route)
 *   iface auto|eth0|wlan0  interface choice (auto: eth0 with a cable, else wlan0)
 *   events [on|off]        asynchronous events on this connection ("ok stream events"; off: "ok events off"):
 *                          event iface NAME|none   event link up|down   event state STATE
 *                          event wifi connected "SSID"   event wifi disconnected   event ip A.B.C.D|none
 *   help
 */
#ifndef NETWORKD_PROTO_H
#define NETWORKD_PROTO_H

#ifndef NETD_SOCK
#define NETD_SOCK	"/run/networkd.sock"	/* override with -D on the build line (host tests) */
#endif
#define NETD_LINE_MAX	256			/* longest request or reply line, with the newline */

#endif
