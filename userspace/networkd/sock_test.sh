#!/bin/bash
# Host test of networkd's control socket (ctl.c, proto.h): networkd runs as an
# ordinary user with a made-up settings file (3 saved networks, one of them WEP: skipped; static address) and a forced interface that does
# not exist (-i nonexist0), so it never touches a real interface.  Cases: commands, status without an interface,
# empty / too long / NUL / split / pipelined lines, 5 clients (4 max), a client that never reads, events, stdin mode,
# no secrets in replies or the log.
# Usage: userspace/networkd/sock_test.sh   (works in /dev/shm/networkd-test, shares test-host.sh's host BearSSL)
set -uo pipefail
H="$(cd "$(dirname "$0")" && pwd)"; SDK="$H/../.."; . "$SDK/sdk.conf"
[ "$(id -u)" != 0 ] || { echo "run as a normal user (networkd must not be able to change the host's network)"; exit 2; }
W=/dev/shm/networkd-test; mkdir -p "$W"; cd "$W" || exit 2
if [ ! -f bearssl-$BEARSSL_VER/libbearssl.a ]; then
    mkdir -p bearssl-$BEARSSL_VER
    tar -xzf "$DL_DIR/bearssl-$BEARSSL_VER.tar.gz" -C bearssl-$BEARSSL_VER --strip-components=1 || exit 2
    ( cd bearssl-$BEARSSL_VER && mkdir -p o && for c in $(find src -name '*.c'); do cc -O2 -c -Iinc -Isrc "$c" -o "o/$(echo "$c" | tr / _).o"; done && ar rcs libbearssl.a o/*.o ) || exit 2
fi
SOCK=$W/networkd.sock
cd "$H" && make -s CC="cc -DNETWORKD_TEST -DNETD_SOCK=\\\"$SOCK\\\"" BEARSSL="$W/bearssl-$BEARSSL_VER" all 2>&1 | tee "$W/build.log"
[ -s "$W/build.log" ] && { echo "FAIL: build warnings"; exit 1; }
mv networkd "$W/networkd-host"; cd "$W" || exit 2
cat > "$W/alisocket" <<'PY'
#!/usr/bin/env python3
import socket, sys
args = sys.argv[2:]
if args and ("\n" in "".join(args) or "\r" in "".join(args)):
    print("alisocket: newline in argument", file=sys.stderr); sys.exit(2)
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(30)
if not args or args == ["-"]:
    lines = (l if l.endswith(b"\n") else l + b"\n" for l in sys.stdin.buffer)
else:
    lines = [(" ".join(args) + "\n").encode()]
out = s.makefile("rb"); rc = 0
for line in lines:
    s.sendall(line)
    for r in out:
        sys.stdout.buffer.write(r); sys.stdout.buffer.flush()
        if r.startswith(b"err"): rc = 1
        if r.startswith((b"ok", b"err")) and not r.startswith(b"ok stream"):
            break
sys.exit(rc)
PY
chmod +x "$W/alisocket"
PSK=TopSecretPass123
python3 -I - "$PSK" <<'PY'
import struct, sys
psk = sys.argv[1].encode()
d = bytearray(5356)
d[0xFE0] = 1                                            # use_last; dhcp flag 0: static
d[0xFE8:0xFFC] = bytes([192,168,7,9, 255,255,255,0, 192,168,7,1, 9,9,9,9, 0,0,0,0])
struct.pack_into("<I", d, 0x1250, 3)
for k, (ssid, enc, key) in enumerate([(b"Home Net", 6, psk), (b"Cafe", 0, b""), (b"Old\"WEP", 1, b"wepkey")]):
    e = 0x1254 + 0xB4 * k
    d[e:e + len(ssid)] = ssid; struct.pack_into("<I", d, e + 0x20, enc); d[e + 0x25:e + 0x25 + len(key)] = key
s = struct.pack("<I", 0x12345678) + bytes(d) + struct.pack("<I", 0x87654321)
open("settings.bin", "wb").write(s + b"\xff" * (0x10000 - len(s)))
PY
rm -f "$SOCK"
./networkd-host -f settings.bin -o 0 -i nonexist0 > daemon.log 2>&1 &
D=$!
for i in $(seq 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
N="timeout 25 ./alisocket $SOCK"
fails=0
check() {	# name, expected rc, grep pattern for the output ("" = none), command...
    local name=$1 want=$2 pat=$3 out rc; shift 3
    out=$("$@" 2>&1); rc=$?
    if [ "$rc" = "$want" ] && { [ -z "$pat" ] || grep -qE -- "$pat" <<<"$out"; }; then echo "ok   $name"
    else echo "FAIL $name (rc=$rc, want $want, pattern '$pat')"; sed 's/^/     | /' <<<"$out"; fails=$((fails + 1)); fi
}
raw() { python3 -I -c "$1" "$SOCK"; }	# a raw client: the script gets the socket path as argv[1]

check "socket mode 0600"           0 '^srw-------' ls -l "$SOCK"
check "help"                       0 '^ok status' $N help
check "status without interface"   0 '^\+ iface=none$' $N status
check "  state down, static, ip"   0 '^\+ ip=none$' bash -c "$N status | grep -E '^\+ (state=down|mode=static|ip=none)$' | wc -l | grep -qx 3 && echo '+ ip=none'"
check "list: 2 networks, no WEP"   0 '^ok list 2$' $N list
check "  quoted SSIDs"             0 'index=1 sec=wpa2-psk usable=1 ssid="Home Net"' $N list
check "scan without wlan0"         1 '^err scan: Wi-Fi not in use$' $N scan
check "connect without wlan0"      1 '^err connect' $N connect 1
check "unknown command"            1 '^err unknown command: frobnicate' $N frobnicate
check "argument to status"         1 '^err status: no arguments$' $N status now
check "static: bad mask"           1 '^err static: usage' $N static 10.0.0.2 255.0.255.0 10.0.0.1 1.1.1.1
check "static: bad address"        1 '^err static: usage' $N static 10.0.0.256 255.255.255.0 10.0.0.1 1.1.1.1
check "static: too many args"      1 '^err static: usage' $N static 10.0.0.2 255.255.255.0 10.0.0.1 1.1.1.1 8.8.8.8 x
check "static ok"                  0 '^ok static$' $N static 10.0.0.2 255.255.255.0 10.0.0.1 1.1.1.1 8.8.8.8
check "dhcp ok, status mode=dhcp"  0 '^\+ mode=dhcp$' bash -c "$N dhcp >/dev/null && $N status"
check "iface bogus"                1 '^err iface' $N iface eth9
check "iface wlan0 (absent)"       0 '^ok iface wlan0$' $N iface wlan0
check "  still no interface"       0 '^\+ iface=none$' $N status
check "disconnect -> state=off"    0 '^\+ state=off$' bash -c "$N disconnect >/dev/null && $N status"
check "reconnect -> state=down"    0 '^\+ state=down$' bash -c "$N reconnect >/dev/null && $N status"
check "stdin mode (pipe)"          0 '^ok list 2$' bash -c "printf 'help\nlist\n' | $N -"
check "stdin mode, no argument"    0 '^ok status' bash -c "echo help | $N"
check "stdin: no final newline"    0 '^ok status' bash -c "printf help | $N -"
check "stdin: err -> rc 1"         1 '^ok status' bash -c "printf 'nope\nhelp\n' | $N -"
check "newline in argument"        2 'newline' $N "$(printf 'status\nhelp')"
# events: a streaming client sees the state changes another client causes
$N events > events.out 2>&1 & E=$!
sleep 0.3; $N disconnect >/dev/null; sleep 0.3; $N reconnect >/dev/null; sleep 0.3; kill $E; wait $E 2>/dev/null
check "events: ok stream"          0 '^ok stream events$' cat events.out
check "events: state off, down"    0 'event state down' bash -c "grep -q '^event state off$' events.out && cat events.out"
check "empty line"                 0 '^err empty$' raw 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"\n  \nhelp\n"); s.settimeout(3); b=b""
while b.count(b"\n")<3: b+=s.recv(999)
print(b.decode(),end="")'
check "too long line: one err, then ok" 0 '^1 err line too long' raw 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"a"*5000+b"\nhelp\n"); s.settimeout(3); b=b""
while b"ok status" not in b: b+=s.recv(999)
l=b.decode().splitlines(); print(sum(x.startswith("err") for x in l), l[0]); assert l[-1].startswith("ok status")'
check "line of 255 bytes is accepted" 0 '^err unknown command: a{20}' raw 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"a"*255+b"\n"); s.settimeout(3); print(s.recv(999).decode(),end="")'
check "NUL byte"                   0 '^err bad line' raw 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"ver\0sion\n"); s.settimeout(3); print(s.recv(999).decode(),end="")'
check "split + pipelined + CRLF"   0 '^ok list 2' raw 'import socket,sys,time; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"he"); time.sleep(0.2); s.sendall(b"lp\r\nlist\n"); s.settimeout(3); b=b""
while b"ok list" not in b: b+=s.recv(999)
print(b.decode(),end="")'
check "5 clients: the 5th refused, then a slot frees" 0 '^refused ok, after close: ok status' raw 'import socket,sys,time
c=[socket.socket(socket.AF_UNIX) for i in range(4)]
for x in c: x.connect(sys.argv[1])
time.sleep(0.3); f=socket.socket(socket.AF_UNIX); f.connect(sys.argv[1]); f.settimeout(3); r=f.recv(999)
assert r==b"err too many clients\n", r
c[0].close(); time.sleep(0.3); g=socket.socket(socket.AF_UNIX); g.connect(sys.argv[1]); g.sendall(b"help\n"); g.settimeout(3)
print("refused ok, after close:", g.recv(999).decode(),end="")'
check "a client that never reads is dropped, others served" 0 '^dropped after [0-9]+ requests; other client: ok status' raw 'import socket,sys,time,subprocess
s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.setblocking(False); n=0; t=time.time()
while time.time()-t<20:
    try: s.send(b"status\n"*100); n+=100
    except BlockingIOError: time.sleep(0.01)
    except (BrokenPipeError, ConnectionResetError): break
    if n%5000==0:
        o=socket.socket(socket.AF_UNIX); o.connect(sys.argv[1]); o.sendall(b"help\n"); o.settimeout(3); assert o.recv(99).startswith(b"ok"); o.close()
else: raise SystemExit("never dropped")
o=socket.socket(socket.AF_UNIX); o.connect(sys.argv[1]); o.sendall(b"help\n"); o.settimeout(3)
print("dropped after %d requests; other client:" % n, o.recv(99).decode(), end="")'
check "daemon alive"               0 '' kill -0 $D
check "no PSK in the log"          1 '' grep -q "$PSK" daemon.log
check "no PSK in replies"          1 '' bash -c "printf 'status\nlist\nhelp\n' | $N - | grep -q '$PSK'"
kill $D; wait $D 2>/dev/null
echo "--- daemon log"; cat daemon.log
[ $fails = 0 ] && echo "ALL PASSED" || { echo "$fails FAILED"; exit 1; }
