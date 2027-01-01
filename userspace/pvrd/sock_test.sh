#!/bin/bash
# Host test of pvrd (control socket, recording, cache, limits, errors).  The daemon reads a .ts file (-T) instead of
# dvr0; the output is checked against the packets of ref.py (python3 -I), which repeats the filter rules packet by
# packet.  Built with ASan/UBSan (no reports allowed).  Runs as a normal user, in /dev/shm/pvrd-test.
# Usage: userspace/pvrd/sock_test.sh [TS_FILE]     (default: testmedia/movie_mpeg2.ts next to the SDK's parent)
set -uo pipefail
H="$(cd "$(dirname "$0")" && pwd)"; SDK="$H/../.."
[ "$(id -u)" != 0 ] || { echo "run as a normal user"; exit 2; }
W=/dev/shm/pvrd-test; rm -rf "$W"; mkdir -p "$W"; cd "$W" || exit 2
SOCK=$W/pvrd.sock
TS=${1:-$SDK/../testmedia/movie_mpeg2.ts}
BIG=$SDK/../testmedia/csa/clear_h264.ts		# video 0x100, audio 0x101, PMT 0x1000
REF="python3 -I $H/ref.py"
[ -f "$TS" ] || { echo "no test .ts: $TS (pass one as argument)"; exit 2; }
ASAN="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"
# test build (ASan): -DPVRD_TEST (the -D option); the socket path is built in (the client too)
make -s -C "$H" clean
make -s -C "$H" CC="cc $ASAN -DPVRD_SOCK=\\\"$SOCK\\\"" TESTFLAGS=-DPVRD_TEST ARENA= > "$W/build.log" 2>&1 || { cat "$W/build.log"; echo "FAIL: build"; exit 1; }
mv "$H/pvrd" "$W/pvrd-test"; make -s -C "$H" clean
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
# production build (no -D, no warnings allowed): dvr0 only, the -T test source is still there
cc -Wall -Wextra -Werror -O2 -DPVRD_SOCK=\"$SOCK\" -I"$H" -I"$H/../common" -o "$W/pvrd-prod" "$H"/{pvrd,rec,ts}.c "$H"/../common/{ctl,fmt}.c "$H/../aliplay/daemon/pfmt.c" || { echo "FAIL: production build"; exit 1; }
[ -s "$W/build.log" ] && { echo "FAIL: build warnings"; cat "$W/build.log"; exit 1; }
PV="timeout 60 $W/alisocket $SOCK"
fails=0
check() {	# name, expected rc, grep pattern for the output ("" = none), command...
	local name=$1 want=$2 pat=$3 out rc; shift 3
	out=$("$@" 2>&1); rc=$?
	if [ "$rc" = "$want" ] && { [ -z "$pat" ] || grep -qE -- "$pat" <<<"$out"; }; then echo "ok   $name"
	else echo "FAIL $name (rc=$rc, want $want, pattern '$pat')"; sed 's/^/     | /' <<<"$out"; fails=$((fails + 1)); fi
}
ok() {		# name, command: must succeed
	local name=$1; shift
	if "$@" >/dev/null 2>&1; then echo "ok   $name"; else echo "FAIL $name"; fails=$((fails + 1)); fi
}
D=0
start() {	# name, args...: a daemon with its log in $W/name.log; ULIM (env) limits the file size (ulimit -f, KiB)
	local name=$1 bin=$2; shift 2
	rm -f "$SOCK"
	( ulimit -f "${ULIM:-unlimited}"; exec "$W/$bin" -S "$SOCK" "$@" ) > "$W/$name.log" 2>&1 &
	D=$!
	for i in $(seq 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
}
stopd() {
	kill $D 2>/dev/null; wait $D 2>/dev/null
	if grep -qE "AddressSanitizer|runtime error|LeakSanitizer" "$W/$1.log"; then
		echo "FAIL $1: sanitizer report"; sed 's/^/     | /' "$W/$1.log" | head -40; fails=$((fails + 1))
	else
		echo "ok   $1: no sanitizer report"
	fi
}
waitev() {	# file, pattern, seconds: waits until an event line shows up
	local i; for i in $(seq $(( $3 * 10 ))); do grep -qE -- "$2" "$1" 2>/dev/null && return 0; sleep 0.1; done; return 1
}
field() {	# the value of key= in the status of a request line (raw output of pvr status)
	sed -n "s/^+ $1=//p" <<<"$2"
}

# ---- daemon A: the source ends at once (EOF), protocol and the file --------------------------------------------
start A pvrd-test -T "$TS"
check "socket mode 0600"            0 '^srw-------' ls -l "$SOCK"
check "help"                        0 '^ok help$' $PV help
check "help"                        0 '^ok help$' $PV help
check "status idle"                 0 '^\+ state=idle$' $PV status
check "unknown command"             1 '^err unknown command: frobnicate' $PV frobnicate
check "status with an argument"     1 '^err status: no arguments' $PV status now
check "record: no arguments"        1 '^err record: usage' $PV record
check "record: relative path"       1 'must be an absolute path' $PV record rel.ts 0x100
check "record: PID 0x2000"          1 'bad PID "0x2000"' $PV record $W/x.ts 0x2000
check "record: PID 0"               1 'bad PID "0"' $PV record $W/x.ts 0
check "record: PID zz"              1 'bad PID "zz"' $PV record $W/x.ts 0x100,zz
check "record: PID 0x1fff"          1 'bad PID' $PV record $W/x.ts 0x1fff
check "record: 13 PIDs"             1 'too many PIDs' $PV record $W/x.ts 0x100,0x101,0x102,0x103,0x104,0x105,0x106,0x107,0x108,0x109,0x10a,0x10b,0x10c
check "record: cache=100"           1 'cache=KB must be 256..8192' $PV record $W/x.ts 0x100 cache=100
check "record: cache=9000"          1 'cache=KB must be' $PV record $W/x.ts 0x100 cache=9000
check "record: limit=0"             1 'bad limit' $PV record $W/x.ts 0x100 limit=0
check "record: limit=12Q"           1 'bad limit' $PV record $W/x.ts 0x100 limit=12Q
check "record: unknown option"      1 'unknown option foo=1' $PV record $W/x.ts 0x100 foo=1
check "record: bad pmt"             1 'bad pmt=PID' $PV record $W/x.ts 0x100 pmt=0x2000
check "record: dir missing"         1 'No such file or directory' $PV record $W/nodir/x.ts 0x100
check "stop: not recording"         1 '^err stop: not recording' $PV stop
check "add_pid: not recording"      1 '^err add_pid: not recording' $PV add_pid 0x101
check "del_pid: not recording"      1 '^err del_pid: not recording' $PV del_pid 0x100
check "add_pid: usage"              1 '^err add_pid: usage' $PV add_pid
touch "$W/exists.ts"
check "record: blanks and UTF-8"   0 '^ok record ' $PV record "\"$W/Okręty wojenne - część 2.ts\"" 0x100
$PV stop >/dev/null 2>&1
check "the file with that name"     0 'exists' bash -c "[ -f '$W/Okręty wojenne - część 2.ts' ] && echo exists"
check "record: existing file"       1 'exists.ts: File exists' $PV record "$W/exists.ts" 0x100
check "empty line"                  0 '^err empty$' python3 -I -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"\n  \nhelp\n"); s.settimeout(3); b=b""
while b.count(b"\n")<3: b+=s.recv(999)
print(b.decode(),end="")' "$SOCK"
check "too long line: one err, then ok" 0 '^1 err line too long' python3 -I -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"a"*5000+b"\nhelp\n"); s.settimeout(3); b=b""
while b"ok help" not in b: b+=s.recv(999)
l=b.decode().splitlines(); print(sum(x.startswith("err") for x in l), l[0]); assert l[-1].startswith("ok help")' "$SOCK"
check "line of 255 bytes is accepted" 0 '^err unknown command: a{20}' python3 -I -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"a"*255+b"\n"); s.settimeout(3); print(s.recv(999).decode(),end="")' "$SOCK"
check "NUL byte"                    0 '^err bad line' python3 -I -c 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"ver\0sion\n"); s.settimeout(3); print(s.recv(999).decode(),end="")' "$SOCK"
check "split + pipelined + CRLF"    0 '^ok help' python3 -I -c 'import socket,sys,time; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"he"); time.sleep(0.2); s.sendall(b"lp\r\nstatus\nhelp\n"); s.settimeout(3); b=b""
while b.count(b"ok help")<2: b+=s.recv(999)
print(b.decode(),end="")' "$SOCK"
check "newline in argument"         2 'newline' $PV "$(printf 'status\nhelp')"
check "5 clients: the 5th refused, then a slot frees" 0 '^refused ok, after close: ok help' python3 -I -c 'import socket,sys,time
c=[socket.socket(socket.AF_UNIX) for i in range(4)]
for x in c: x.connect(sys.argv[1])
time.sleep(0.3); f=socket.socket(socket.AF_UNIX); f.connect(sys.argv[1]); f.settimeout(3); r=f.recv(999)
assert r==b"err too many clients\n", r
c[0].close(); time.sleep(0.3); g=socket.socket(socket.AF_UNIX); g.connect(sys.argv[1]); g.sendall(b"help\n"); g.settimeout(3); b=b""
while b"ok help" not in b: b+=g.recv(999)
print("refused ok, after close: ok help",end="")' "$SOCK"
check "a client that never reads is dropped, others served" 0 '^dropped after [0-9]+ requests; other client: ok help' python3 -I -c 'import socket,sys,time
s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.setblocking(False); n=0; t=time.time()
while time.time()-t<20:
    try: s.send(b"status\n"*100); n+=100
    except BlockingIOError: time.sleep(0.01)
    except (BrokenPipeError, ConnectionResetError): break
    if n%5000==0:
        o=socket.socket(socket.AF_UNIX); o.connect(sys.argv[1]); o.sendall(b"help\n"); o.settimeout(3); b=b""
        while b"ok help" not in b: b+=o.recv(999)
        o.close()
else: raise SystemExit("never dropped")
o=socket.socket(socket.AF_UNIX); o.connect(sys.argv[1]); o.sendall(b"help\n"); o.settimeout(3); b=b""
while b"ok help" not in b: b+=o.recv(999)
print("dropped after %d requests; other client: ok help" % n, end="")' "$SOCK"
# events: a stream connection sees the record start and end
$PV events > "$W/ev.out" 2>&1 & EV=$!
sleep 0.3
check "record: whole source (EOF)"  0 '^ok record ' $PV record "$W/full.ts" 0x100,0x1000
waitev "$W/ev.out" 'record_stopped .*reason=eof' 5
kill $EV 2>/dev/null; wait $EV 2>/dev/null
check "events: stream, started, stopped" 0 '^ok stream events$' cat "$W/ev.out"
check "  event record_started"      0 'event record_started /dev/shm/pvrd-test/full.ts' cat "$W/ev.out"
check "  event record_stopped eof"  0 'event record_stopped .*bytes=1192108 .*drops=0 reason=eof' cat "$W/ev.out"
check "  file = the reference (PAT, PMT, video)" 0 'same=1' $REF cmp "$TS" "$W/full.ts" 0x100 0x1000
check "  file mode 0644"            0 '^-rw-r--r--' ls -l "$W/full.ts"
check "  status after: stopped, counters" 0 '^\+ drops=0$' $PV status
check "  cc gaps none"              0 'cc_gap_events=0 ' $REF cc "$W/full.ts"
check "limit=100K: whole packets, prefix" 0 'same=1' bash -c "$PV record $W/lim.ts 0x100,0x1000 limit=100K | grep -q '^ok record' && sleep 0.5 && $REF cmp '$TS' '$W/lim.ts' prefix 0x100 0x1000 && [ \$(stat -c %s '$W/lim.ts') = 102272 ]"
check "pmt=0x1000 given explicitly" 0 'same=1' bash -c "$PV record $W/pmt.ts 0x100 pmt=0x1000 >/dev/null && sleep 0.5 && $REF cmp '$TS' '$W/pmt.ts' pmt=0x1000 0x100"
check "duplicate PID in the list"  0 '^ok record' $PV record "$W/dup.ts" 0x100,0x100,0x100
check "file exists after the record" 0 'exists' bash -c "$PV record $W/full.ts 0x100 | grep -E 'exists'"
stopd A

# ---- daemon B: a fast source (-R 40000 kbit/s): the audio starts at ~9.5 MB; add/del PIDs in the middle -------------
if [ -f "$BIG" ]; then
	start B pvrd-test -T "$BIG" -R 40000
	$PV events > "$W/evb.out" 2>&1 & EVB=$!
	sleep 0.3
	check "record: video + audio" 0 '^ok record ' $PV record "$W/mid.ts" 0x100,0x101
	check "status: recording" 0 '^\+ state=recording$' $PV status
	check "add_pid 0x1000 (PMT, recorded already)" 1 'already' $PV add_pid 0x1000
	check "del_pid 0 refused" 1 'cannot be removed' $PV del_pid 0
	check "del_pid 0x1000 (PMT) refused" 1 'cannot be removed' $PV del_pid 0x1000
	check "del_pid 0x7ff: not recorded" 1 'not recorded' $PV del_pid 0x7ff
	check "del_pid 0x101 (before the audio starts)" 0 '^ok del_pid 0x0101$' $PV del_pid 0x101
	check "status: no 0x101" 0 '^\+ pids=0x0000,0x0100,0x1000$' $PV status
	sleep 1
	check "add_pid 0x101 again" 0 '^ok add_pid 0x0101$' $PV add_pid 0x101
	check "add_pid 0x101 twice" 1 'recorded already' $PV add_pid 0x101
	check "status: pids list" 0 '^\+ pids=0x0000,0x0100,0x1000,0x0101$' $PV status
	sleep 1.5
	check "stop: waits for the file, ok stop" 0 '^ok stop bytes=[1-9][0-9]* sec=[0-9]+ drops=0$' $PV stop
	check "stop again: not recording" 1 'not recording' $PV stop
	waitev "$W/evb.out" 'record_stopped' 3
	kill $EVB 2>/dev/null; wait $EVB 2>/dev/null
	check "  event record_stopped reason=stop" 0 'reason=stop' cat "$W/evb.out"
	check "  file: audio packets recorded after the re-add" 0 'audio=' python3 -I -c 'import sys; d=open(sys.argv[1],"rb").read(); n=sum(1 for i in range(0,len(d),188) if ((d[i+1]&0x1f)<<8|d[i+2])==0x101); print("audio=%d" % n); assert 0 < n < 3332' "$W/mid.ts"
	check "  file: CC continuous on every PID (no drops)" 0 'cc_gap_events=0 ' $REF cc "$W/mid.ts"
	stopd B
else
	echo "skip B: no $BIG"
fi

# ---- daemon C: limit=SEC on a slow source (1000 kbit/s, 125 kB/s) -----------------------------------------------
start C pvrd-test -T "$TS" -R 1000
$PV events > "$W/evc.out" 2>&1 & EVC=$!
sleep 0.3
check "limit=2s on a slow source" 0 '^ok record ' $PV record "$W/sec.ts" 0x100 limit=2s
waitev "$W/evc.out" 'record_stopped .*reason=limit' 6
kill $EVC 2>/dev/null; wait $EVC 2>/dev/null
check "  event record_stopped reason=limit sec=2" 0 'reason=limit' cat "$W/evc.out"
check "  sec=2 and about 250 kB written" 0 '' bash -c "grep -q 'record_stopped' '$W/evc.out' && grep -q 'sec=2 ' '$W/evc.out' && s=\$(stat -c %s '$W/sec.ts') && [ \$s -gt 180000 ] && [ \$s -lt 330000 ]"
check "  whole packets" 0 'mod' bash -c "[ \$(( \$(stat -c %s '$W/sec.ts') % 188 )) = 0 ] && echo mod0"
stopd C

# ---- daemon P: a disk that cannot be written: refused before recording, no file left -----------------------------
ULIM=0 start P pvrd-test -T "$TS"
check "record: the first write fails" 1 '^err .*File too large' $PV record "$W/nowrite.ts" 0x100
check "  no file left" 0 '' bash -c "[ ! -e '$W/nowrite.ts' ]"
check "  status: idle" 0 '^\+ state=idle$' $PV status
stopd P

# ---- daemon D: a slow disk (-D 1000 kbit/s): the cache fills, the newest chunks are dropped (limit= counts the
# packets the reader took in, so out + drops = limit / 188 exactly) -----------------------------------------------
start D pvrd-test -T "$TS" -D 1000
$PV events > "$W/evd.out" 2>&1 & EVD=$!
sleep 0.3
check "record: slow disk, cache=512, limit=1100000" 0 '^ok record ' $PV record "$W/slow.ts" 0x100,0x1000 cache=512 limit=1100000
check "status: cache capped at 512 kB" 0 '^\+ cache_kb_max=512$' $PV status
waitev "$W/evd.out" 'record_stopped' 20
kill $EVD 2>/dev/null; wait $EVD 2>/dev/null
check "  event: cache level" 0 'event cache level=' cat "$W/evd.out"
check "  event: record_stopped reason=limit" 0 'reason=limit' cat "$W/evd.out"
check "  out + drops = packets taken in (limit / 188)" 0 '' bash -c "
	drops=\$(sed -n 's/.*drops=\([0-9]*\).*/\1/p' '$W/evd.out' | tail -1)
	out=\$(( \$(stat -c %s '$W/slow.ts') / 188 ))
	echo \"out=\$out drops=\$drops\"; [ \$((out + drops)) = 5851 ] && [ \$drops -gt 0 ]"
check "  drops show as CC gaps in the file" 0 'cc_gap_events=[1-9]' $REF cc "$W/slow.ts"
check "  whole packets in the file" 0 "mod0" bash -c "[ \$(( \$(stat -c %s '$W/slow.ts') % 188 )) = 0 ] && echo mod0"
stopd D

# ---- daemon D2: the same slow disk under a source that comes at its own pace (-R): the warning.  (With the whole
# input at once the recording is already stopping before the cache has been half full for 2 seconds: no warning.) ----
start D2 pvrd-test -T "$TS" -R 1600 -D 500
$PV events > "$W/evd2.out" 2>&1 & EVD=$!
sleep 0.3
check "record: slow disk, live source" 0 '^ok record ' $PV record "$W/slow2.ts" 0x100,0x1000 cache=512
waitev "$W/evd2.out" 'record_stopped' 30
kill $EVD 2>/dev/null; wait $EVD 2>/dev/null
check "  event: disk_slow" 0 'event disk_slow write_kbps=' cat "$W/evd2.out"
stopd D2

# ---- daemon E: the file limit (ulimit -f) makes write() fail: the recording ends by itself with reason=error ----
ULIM=300 start E pvrd-test -T "$TS" -R 1000
$PV events > "$W/eve.out" 2>&1 & EVE=$!
sleep 0.3
check "record: disk fails after 300 kB" 0 '^ok record ' $PV record "$W/err.ts" 0x100
sleep 5
check "status: idle, last_reason=error" 0 '^\+ last_reason=error$' $PV status
check "status: last_error" 0 '^\+ last_error=File too large$' $PV status
check "stop after it ended: not recording" 1 '^err stop: not recording' $PV stop
kill $EVE 2>/dev/null; wait $EVE 2>/dev/null
check "  event error: write" 0 'event error write .*File too large' cat "$W/eve.out"
check "  event record_stopped reason=error" 0 'event record_stopped .* reason=error' cat "$W/eve.out"
check "  file not bigger than the limit" 0 'ok' bash -c "[ \$(stat -c %s '$W/err.ts') -le \$((300*1024)) ] && echo ok"
stopd E

# ---- production build: no -D, no test source: the recorder needs dvr0 ------------------------------------------
rm -f "$SOCK"
( exec "$W/pvrd-prod" ) > "$W/P.log" 2>&1 & P=$!
for i in $(seq 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
check "production: no arguments (-S is refused)" 2 'usage' "$W/pvrd-prod" -S "$W/x.sock"
check "production: record without dvr0" 1 'dvr0: No such file or directory' $PV record "$W/nodvr.ts" 0x100
check "production: the file was not left behind" 1 '' test -e "$W/nodvr.ts"
check "production: the options the application sends" 1 'dvr0: No such file or directory' $PV record "$W/nodvr.ts" 0x100 pmt=0x1000 limit=1G
kill $P 2>/dev/null; wait $P 2>/dev/null
if grep -qE "AddressSanitizer|runtime error" "$W/P.log"; then echo "FAIL production log"; fails=$((fails + 1)); else echo "ok   production: clean log"; fi

# ---- the memory numbers --------------------------------------------------------------------------------------
echo "--- sizes (production build, MIPS build: see the report)"
size "$W/pvrd-prod" 2>/dev/null || true
[ $fails = 0 ] && echo "ALL PASSED" || { echo "$fails FAILED"; exit 1; }
