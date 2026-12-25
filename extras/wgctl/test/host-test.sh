#!/bin/sh
# Host tests of wgctl: keys against wg, config parser, and set/show/up/down in a private user+net+mount namespace
# (the host kernel's wireguard module answers there; ip(8) is used by the test only, not by wgctl).
# usage: test/host-test.sh [path/to/wgctl]     (default: ../wgctl)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
W=${1:-$HERE/../wgctl}
fail() { echo "FAIL: $*"; exit 1; }
ok() { echo "ok: $*"; }

# 1. keys: genkey/pubkey agree with wg; genkey is clamped; formats are 44 characters
command -v wg >/dev/null 2>&1 || fail "wg (wireguard-tools) needed for the key cross-check"
for i in 1 2 3 4 5 6 7 8; do
	k=$("$W" genkey)
	[ "$(printf '%s' "$k" | wc -c)" = 44 ] || fail "genkey length: $k"
	p1=$(echo "$k" | "$W" pubkey)
	p2=$(echo "$k" | wg pubkey)
	[ "$p1" = "$p2" ] || fail "pubkey of $k: wgctl $p1, wg $p2"
done
ok "genkey/pubkey: 8 keys match wg pubkey"
k=$("$W" genkey)
bytes=$(printf '%s' "$k" | base64 -d | od -An -tx1 | tr -d ' \n')
[ "$(echo "$bytes" | cut -c1-2)" != "" ] && [ $(( 0x$(echo "$bytes" | cut -c1-2) & 7 )) = 0 ] || fail "genkey not clamped (byte 0)"
[ $(( 0x$(echo "$bytes" | cut -c63-64) & 0xc0 )) = 64 ] || fail "genkey not clamped (byte 31)"
ok "genkey clamping"
[ "$("$W" genpsk | wc -c)" = 45 ] || fail "genpsk length"
echo "AAAA" | "$W" pubkey >/dev/null 2>&1 && fail "pubkey accepted a short key" || ok "pubkey rejects a bad key"

# 2. parser: the sample parses; broken files fail with file:line
out=$("$W" parse "$HERE/sample.conf" 2>&1) || fail "parse sample.conf: $out"
echo "$out" | grep -q '^peer: .*(preshared)$' || fail "parse: preshared peer missing"
echo "$out" | grep -q '  allowed: 10.10.0.0/16' || fail "parse: AllowedIPs"
echo "$out" | grep -q '  endpoint: 198.51.100.7:51821' || fail "parse: endpoint"
echo "$out" | grep -q 'DNS ignored' || fail "parse: DNS warning"
ok "parse sample.conf"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
key=$("$W" genkey)
bad() { printf '%s\n' "$1" > "$T/b.conf"; if "$W" parse "$T/b.conf" >/dev/null 2>"$T/err"; then fail "accepted: $1"; fi; grep -q "b.conf:$2:" "$T/err" || fail "no line $2 error for: $1 ($(cat "$T/err"))"; }
bad "[Interface]
PrivateKey = short" 2
bad "[Interface]
PrivateKey = $key
Foo = 1" 3
bad "PrivateKey = $key" 1
bad "[Interface]
PrivateKey = $key
Address = 10.0.0.1/24, 10.1.0.1/24" 3
bad "[Interface]
PrivateKey = $key
[Peer]
PublicKey = $key
Endpoint = [::1]:51820" 5
printf '[Interface]\nPrivateKey = %s\nAddress = 10.0.0.1/24, fd00::1/64\n' "$key" > "$T/v6.conf"
"$W" parse "$T/v6.conf" 2>"$T/err" >/dev/null || fail "IPv6 Address must be ignored, not fatal"
grep -q 'IPv6 Address ignored' "$T/err" || fail "IPv6 Address warning"
ok "parse errors (file:line) and IPv6 warning"

# 3. netns: set/show/up/down against the module (skipped when user namespaces are off)
if unshare -rmn true 2>/dev/null; then
	unshare -rmn sh "$HERE/ns-test.sh" "$W" || fail "namespace test"
else
	echo "skip: no user namespace (netns tests)"
fi
echo "ALL OK"
