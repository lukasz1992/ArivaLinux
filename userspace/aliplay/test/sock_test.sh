#!/bin/bash
# sock_test.sh: the socket protocol of aliplayerd on the host (the playback is test/play_stub.c).
# Usage: sock_test.sh DIR_WITH_HOST_BINARIES   (aliplayerd-host, aliplay-host from make host)
set -u
B=${1:?dir with aliplayerd-host and aliplay-host}
SOCK=/tmp/aliplayerd-host.sock
F=${CORPUS:?set CORPUS (see md5_check.sh)}/fate-suite/ac3/millers_crossing_4.0.ac3
rm -f $SOCK
"$B/aliplayerd-host" > /tmp/aliplayerd-host.log 2>&1 &
D=$!
sleep 0.5
A="timeout 10 $B/aliplay-host"
echo "\$ aliplay status";              $A status;              echo "  rc=$?"
echo "\$ aliplay info (nothing known)"; $A info;                echo "  rc=$?"
echo "\$ aliplay info x";              $A info x;              echo "  rc=$?"
echo "\$ aliplay play (nothing open)"; $A play;                echo "  rc=$?"
echo "\$ aliplay open $F";             $A open $F;             echo "  rc=$?"
echo "\$ aliplay open /nonexistent";   $A open /nonexistent;   echo "  rc=$?"
echo "\$ aliplay status";              $A status;              echo "  rc=$?"
echo "\$ aliplay play";                $A play;                echo "  rc=$?"
echo "\$ aliplay play (again)";        $A play;                echo "  rc=$?"
echo "\$ aliplay status (playing)";    $A status;              echo "  rc=$?"
echo "\$ aliplay pause";               $A pause;               echo "  rc=$?"
echo "\$ aliplay frobnicate";          $A frobnicate;          echo "  rc=$?"
sleep 3
echo "\$ aliplay status (after end)";  $A status;              echo "  rc=$?"
echo "\$ aliplay play";                $A play;                echo "  rc=$?"
sleep 0.3
echo "\$ aliplay stop";                $A stop;                echo "  rc=$?"
sleep 0.5
echo "\$ aliplay status (stopped)";    $A status;              echo "  rc=$?"

# raw socket cases: RAW 'bytes to send' SECONDS -> every line the daemon sent back in that time
RAW() { python3 -I -c '
import socket, sys, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); s.connect(sys.argv[1])
s.sendall(sys.argv[2].encode().decode("unicode_escape").encode("latin-1")); s.settimeout(0.2)
end, got = time.time() + float(sys.argv[3]), b""
while time.time() < end:
    try:
        d = s.recv(4096)
        if not d: break
        got += d
    except socket.timeout: pass
for l in got.decode(errors="replace").splitlines(): print("  <", l)
' "$SOCK" "$1" "$2"; }
echo "\$ (empty line, then status)";     RAW '\nstatus\n' 0.5
echo "\$ (a 600 byte line, then status)"; RAW "$(printf 'x%.0s' $(seq 600))\\nstatus\\n" 0.5
echo "\$ (play and stop in one write)";  $A open $F >/dev/null; RAW 'play\nstop\n' 1.0
sleep 0.3
echo "\$ aliplay status (after play+stop)"; $A status;            echo "  rc=$?"
ln -sf "$F" /tmp/aliplay_sock_test_link
echo "\$ aliplay open (a symlink)";     $A open /tmp/aliplay_sock_test_link; echo "  rc=$?"
rm -f /tmp/aliplay_sock_test_link
echo "\$ aliplay open (a path of 300)"; $A open "/$(printf 'p%.0s' $(seq 300))"; echo "  rc=$?"
echo "\$ socket mode";                  stat -c '  %A' $SOCK
echo "\$ (a client that sends and never reads)"
python3 -I -c '
import socket, sys, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); s.connect(sys.argv[1])
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
s.setblocking(False); sent = 0
try:
    for i in range(200000):
        s.send(b"status\n"); sent += 1
except (BlockingIOError, BrokenPipeError, ConnectionResetError) as e: pass
time.sleep(0.5)
try:
    s.setblocking(True); s.settimeout(1); s.send(b"status\n"); print("  slow client: still connected after", sent, "requests")
except Exception as e: print("  slow client: dropped by the daemon after", sent, "requests (" + type(e).__name__ + ")")
' "$SOCK" &
P=$!
sleep 0.3
T0=$(date +%s%N); $A status; echo "  rc=$? (while the slow client is there: $(( ($(date +%s%N) - T0) / 1000000 )) ms)"
wait $P
# the source info: a listener sees the events of a whole playback (the stub publishes kernel, video, the same
# video again, audio, a changed video); "info" in the middle, "info" after the end
echo "\$ (a listener during open + play: info, then the events)"
$A open $F >/dev/null
RAW 'info\n' 2.8 > /tmp/aliplay_sock_test_ev &
L=$!
sleep 0.2
$A play >/dev/null
sleep 0.3
echo "\$ aliplay info (playing)";       $A info;                echo "  rc=$?"
wait $L; cat /tmp/aliplay_sock_test_ev; rm -f /tmp/aliplay_sock_test_ev
echo "\$ aliplay info (after the end)"; $A info;                echo "  rc=$?"
echo "\$ (event format check)"
EV_RE='^event info (video codec=[a-z0-9]+|audio codec=[a-z0-9]+|kernel frames=[0-9]+)( [a-z_]+=[^ =]+)*$'
$A open $F >/dev/null
python3 -I -c '
import re, socket, sys, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); s.connect(sys.argv[1])
s.sendall(b"play\n"); s.settimeout(0.2)
end, got = time.time() + 2.8, b""
while time.time() < end:
    try:
        d = s.recv(4096)
        if not d: break
        got += d
    except socket.timeout: pass
ev = [l for l in got.decode().splitlines() if l.startswith("event info ")]
bad = [l for l in ev if not re.match(sys.argv[2], l) or len(l) + 1 > 256]
kinds = sorted(set(l.split()[2] for l in ev))
print("  %d info events, kinds %s, %d malformed%s" % (len(ev), ",".join(kinds), len(bad), "".join("\n  BAD " + b for b in bad)))
print("  end event last:", got.decode().splitlines()[-1].startswith("event end "))
' "$SOCK" "$EV_RE"
echo "\$ kill -USR1 (the daemon lives on)"; kill -USR1 $D; sleep 0.2; $A status; echo "  rc=$?"
kill $D; wait $D 2>/dev/null
echo "--- daemon log"; cat /tmp/aliplayerd-host.log
