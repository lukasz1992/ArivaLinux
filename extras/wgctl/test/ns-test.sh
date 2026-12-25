#!/bin/sh
# run inside: unshare -rmn sh test/ns-test.sh WGCTL   (private /etc and /run; the host's wireguard module is used)
set -eu
W=$1; HERE=$(cd "$(dirname "$0")" && pwd)
fail() { echo "FAIL (ns): $*"; exit 1; }
mount -t tmpfs none /run && mount -t tmpfs none /etc && mkdir -p /etc/wireguard /run/wgctl
ip link add eth0 type dummy && ip addr add 192.168.50.2/24 dev eth0 && ip link set eth0 up
ip route add default via 192.168.50.1
ip route show | grep -q '^default via 192.168.50.1 dev eth0' || fail "default route"

P1=$($W genkey); PUB1=$(echo "$P1" | wg pubkey); PSK=$($W genpsk); PEER=$(wg genkey | wg pubkey)
PEER2=$(wg genkey | wg pubkey)
rm -f /tmp/wgctl-test-postup /tmp/wgctl-test-predown
cat > /etc/wireguard/wg0.conf <<CONF
[Interface]
PrivateKey = $P1
Address = 10.9.0.2/24
ListenPort = 51820
MTU = 1400
PostUp = echo up-%i > /tmp/wgctl-test-postup
PreDown = echo down-%i > /tmp/wgctl-test-predown

[Peer]
PublicKey = $PEER
PresharedKey = $PSK
AllowedIPs = 10.9.1.0/24, 10.10.0.0/16
Endpoint = 192.0.2.1:51820
PersistentKeepalive = 25

[Peer]
PublicKey = $PEER2
AllowedIPs = 0.0.0.0/0
Endpoint = 198.51.100.7:51821
CONF

# up
"$W" up wg0 || fail "up"
ip -o -4 addr show wg0 | grep -q 'inet 10.9.0.2/24' || fail "address"
ip -o link show wg0 | grep -q 'mtu 1400' || fail "mtu"
ip -o link show wg0 | grep -q 'state UP\|,UP' || fail "link up"
ip route show | grep -q '^10.9.1.0/24 dev wg0' || fail "route 10.9.1.0/24"
ip route show | grep -q '^10.10.0.0/16 dev wg0' || fail "route 10.10.0.0/16"
ip route show | grep -q '^0.0.0.0/1 dev wg0' || fail "route 0/1"
ip route show | grep -q '^128.0.0.0/1 dev wg0' || fail "route 128/1"
ip route show | grep -q '^198.51.100.7 via 192.168.50.1 dev eth0' || fail "endpoint host route"
ip route show | grep -q '^default via 192.168.50.1 dev eth0' || fail "default route must stay"
[ "$(cat /tmp/wgctl-test-postup)" = "up-wg0" ] || fail "PostUp hook"

# show: key, port, peers, endpoint, allowed IPs, keepalive
out=$("$W" show wg0)
echo "$out" | grep -q "public key: $PUB1" || fail "show: public key"
echo "$out" | grep -q 'listening port: 51820' || fail "show: port"
echo "$out" | grep -q "peer: $PEER" || fail "show: peer"
echo "$out" | grep -q 'endpoint: 192.0.2.1:51820' || fail "show: endpoint"
echo "$out" | grep -q 'allowed ips: 10.9.1.0/24, 10.10.0.0/16' || fail "show: allowed ips"
echo "$out" | grep -q 'persistent keepalive: every 25 seconds' || fail "show: keepalive"
echo "$out" | grep -q 'latest handshake: never' || fail "show: handshake"

# set: add a peer, change the allowed IPs of the first, then remove the second
P3=$(wg genkey | wg pubkey)
"$W" set wg0 peer "$P3" allowed-ips 10.20.0.0/16 persistent-keepalive 10 || fail "set add peer"
"$W" show wg0 | grep -q "peer: $P3" || fail "set: new peer"
"$W" set wg0 peer "$PEER" allowed-ips 10.30.0.0/24 || fail "set allowed-ips"
"$W" show wg0 | grep -q 'allowed ips: 10.30.0.0/24$' || fail "set: allowed-ips replaced"
"$W" set wg0 peer "$P3" remove || fail "set remove"
"$W" show wg0 | grep -q "peer: $P3" && fail "set: removed peer still there"
"$W" set wg0 listen-port 51821 && "$W" show wg0 | grep -q 'listening port: 51821' || fail "set listen-port"
"$W" set nosuch listen-port 1 2>/dev/null && fail "set on a missing interface" || true

# down: hooks, endpoint host route gone, link gone, default route kept
"$W" down wg0 || fail "down"
[ "$(cat /tmp/wgctl-test-predown)" = "down-wg0" ] || fail "PreDown hook"
ip link show wg0 >/dev/null 2>&1 && fail "link still there" || true
ip route show | grep -q '^198.51.100.7' && fail "endpoint host route left behind" || true
ip route show | grep -q '^default via 192.168.50.1 dev eth0' || fail "default route lost"
"$W" down wg0 2>/dev/null && fail "second down should fail" || true

# up again (the state dir and config are reused), then the config error path
"$W" up wg0 && ip link show wg0 >/dev/null && "$W" down wg0 || fail "up/down again"
echo "ok (ns): set/show/up/down, routes, hooks, endpoint host route"
