# wgctl: WireGuard without wg, wg-quick and ip

Static musl binary for the C3503D (IPv4 only). It talks to the `wireguard` module (generic netlink for
configuration, rtnetlink for the link, ioctl for address/MTU/flags/routes). Curve25519 comes from BearSSL.

    wgctl genkey | genpsk | pubkey < PRIVATE
    wgctl show [IF]
    wgctl set IF [private-key FILE] [listen-port N] [peer KEY [preshared-key FILE] [endpoint HOST:PORT]
                  [allowed-ips CIDR,...] [persistent-keepalive N] [remove]]...
    wgctl up IF | down IF         # /etc/wireguard/IF.conf (wg-quick format, subset below)
    wgctl parse FILE              # check a config, change nothing

`up`/`down` read `[Interface]` PrivateKey, Address (one IPv4 CIDR), ListenPort, MTU (default 1420), Table (`off`),
PreUp/PostUp/PreDown/PostDown (`sh -c`, `%i` = interface), and `[Peer]` PublicKey, PresharedKey, AllowedIPs,
Endpoint (IPv4 or a name, resolved at `up`), PersistentKeepalive. DNS, SaveConfig and FwMark are ignored with a warning.
IPv6 entries are ignored with a warning.

Routes: each AllowedIPs entry is a route through the interface. `0.0.0.0/0` becomes `0.0.0.0/1` + `128.0.0.0/1`
(the default route stays), and the endpoint of such a peer gets a host route through the old default gateway.
`down` removes those host routes (`/run/wgctl/IF.routes`) and the link.

Build (SDK): `make CC=<SDK_CC> BEARSSL=<BearSSL build dir> OUT=<dir> install` (see scripts/20-userspace.sh).
Host tests: `test/host-test.sh [path/to/wgctl]` (needs `wg`; the netns part needs unprivileged user namespaces).
