#!/bin/bash
# Host tests of satipd: builds it with the fake backend (synthetic TS, no hardware) and checks
# RTSP (OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, errors), RTP (7x188, PT 33, PIDs), RTCP (SR, SDES,
# APP SES1), liveness (RR keeps the session, silence drops it and frees the tuner) and HTTP (curl).
# Usage: extras/satipd/test-host.sh   (works in /dev/shm/satipd-test; ports RP/HP, default 15554/15875)
set -euo pipefail
H="$(cd "$(dirname "$0")" && pwd)"
W=/dev/shm/satipd-test
mkdir -p "$W"; cd "$W"
CC="${CC:-cc}"
RP="${RP:-15554}"; HP="${HP:-15875}"

$CC -std=gnu11 -Wall -Wextra -O2 -DWITH_FAKE -o satipd "$H"/*.c
./satipd -F -b 127.0.0.1 -p "$RP" -P "$HP" -v > satipd.log 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null || true' EXIT
sleep 0.5
cat > "$W/client.py" <<'PY'
# RTSP/RTP/RTCP test client (stdlib only, run with python3 -I)
import socket, sys, time, re, json
H = '127.0.0.1'; RP = int(sys.argv[1]); HP = int(sys.argv[2])
fails = 0

def check(name, cond, info=''):
    global fails
    print(('PASS ' if cond else 'FAIL ') + name + ('' if cond or not info else ' :: ' + str(info)))
    if not cond:
        fails += 1

class Rtsp:
    def __init__(self):
        self.s = socket.create_connection((H, RP)); self.s.settimeout(3)
        self.buf = b''; self.cseq = 0
    def req(self, method, url, headers=(), raw=None):
        self.cseq += 1
        msg = raw if raw is not None else (f"{method} {url} RTSP/1.0\r\nCSeq: {self.cseq}\r\n" + ''.join(h + '\r\n' for h in headers) + '\r\n')
        self.s.sendall(msg.encode())
        return self.resp()
    def resp(self):
        while b'\r\n\r\n' not in self.buf:
            d = self.s.recv(4096)
            if not d: raise EOFError('closed')
            self.buf += d
        head, _, rest = self.buf.partition(b'\r\n\r\n')
        lines = head.decode().split('\r\n')
        code = int(lines[0].split()[1])
        hdrs = {}
        for l in lines[1:]:
            k, _, v = l.partition(':'); hdrs[k.strip().lower()] = v.strip()
        n = int(hdrs.get('content-length', 0))
        while len(rest) < n:
            rest += self.s.recv(4096)
        self.buf = rest[n:]
        return code, hdrs, rest[:n].decode(errors='replace')

def ts_pids(data):
    pids = set()
    for i in range(0, len(data) - 187, 188):
        pids.add(((data[i + 1] & 0x1f) << 8) | data[i + 2])
    return pids

TUNE = 'src=1&freq=11494&pol=h&msys=dvbs2&sr=27500&mtype=8psk&fec=23&ro=35&plts=on'
URL = 'rtsp://%s:%d/' % (H, RP)

# ---- RTSP basics ----
c1 = Rtsp()
code, h, b = c1.req('OPTIONS', URL)
check('OPTIONS 200 with Public', code == 200 and 'DESCRIBE' in h.get('public', ''), code)
code, h, b = c1.req('DESCRIBE', '%s?%s&pids=0,17' % (URL, TUNE), ['Accept: application/sdp'])
check('DESCRIBE 200', code == 200, code)
check('SDP has video m-line and fmtp', 'm=video 0 RTP/AVP 33' in b and
      'a=fmtp:33 ver=1.0;src=1;tuner=1,0,0,0,11494,h,dvbs2,8psk,on,35,27500,23;pids=0' in b, b)
code, h, b = c1.req('DESCRIBE', URL, ['Accept: application/sdp'])
check('DESCRIBE without params 200', code == 200, code)
code, h, b = c1.req('PLAY', URL, ['Session: 12345678'])
check('PLAY without session 454', code == 454, code)
code, h, b = c1.req('PAUSE', URL)
check('PAUSE 501', code == 501, code)
code, h, b = c1.req('SETUP', URL + '?' + 'src=1&pids=0', ['Transport: RTP/AVP;unicast;client_port=40000-40001'])
check('SETUP without freq on idle tuner 404', code == 404, code)
code, h, b = c1.req('SETUP', '%s?%s&pids=0,17,18' % (URL, TUNE), ['Transport: RTP/AVP;multicast;client_port=40000-40001'])
check('SETUP multicast 461', code == 461, code)
code, h, b = c1.req('SETUP', '%s?%s&pids=0,17,18' % (URL, TUNE), ['Transport: RTP/AVP;unicast'])
check('SETUP without client_port 400', code == 400, code)

many = ','.join(str(i) for i in range(100, 149))
code, h, b = c1.req('SETUP', '%s?%s&pids=%s' % (URL, TUNE, many), ['Transport: RTP/AVP;unicast;client_port=40000-40001'])
check('SETUP with 49 PIDs 503', code == 503, code)

# ---- SETUP / PLAY / RTP ----
code, h, b = c1.req('SETUP', '%s?%s&pids=0,17,18' % (URL, TUNE), ['Transport: RTP/AVP;unicast;client_port=40000-40001'])
check('SETUP 200', code == 200, code)
sid = h.get('session', '').split(';')[0]
sp = int(re.search(r'server_port=(\d+)-', h.get('transport', '')).group(1)) if 'server_port' in h.get('transport', '') else 0
check('SETUP returns session and server_port', bool(sid) and sp > 0, h)
c2 = Rtsp()
code, h2, b2 = c2.req('SETUP', '%s?%s' % (URL, TUNE), ['Transport: RTP/AVP;unicast;client_port=40002-40003'])
check('second client SETUP 503 (tuner busy)', code == 503, code)
code, _, _ = c2.req('OPTIONS', URL)
check('OPTIONS still answered while busy', code == 200, code)
code, _, _ = c1.req('PLAY', URL, ['Session: ' + sid])
check('PLAY 200', code == 200, code)

u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind((H, 40000)); u.settimeout(0.3)
cu = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); cu.bind((H, 40001)); cu.settimeout(0.3)
import select
def drain(secs, rtp_list, rtcp_list):
    t0 = time.time()
    while time.time() - t0 < secs:
        r, _, _ = select.select([u, cu], [], [], 0.05)
        for sk in r:
            try:
                (rtp_list if sk is u else rtcp_list).append(sk.recv(2000))
            except OSError:
                pass
pk = []; rtcp = []
drain(1.5, pk, rtcp)
check('RTP packets received (>=100 in 1.5 s)', len(pk) >= 100, len(pk))
check('RTP header V=2, PT 33, 1316 payload', all(len(p) == 12 + 1316 and p[0] == 0x80 and p[1] == 33 for p in pk))
check('7x188 TS with sync bytes', all(all(p[12 + i * 188] == 0x47 for i in range(7)) for p in pk))
pids = set()
for p in pk:
    pids |= ts_pids(p[12:])
check('only the wanted PIDs (0, 17, 18)', pids <= {0, 17, 18} and len(pids) > 0, pids)
seqs = [int.from_bytes(p[2:4], 'big') for p in pk]
check('RTP sequence numbers consecutive', all(((b - a) & 0xffff) == 1 for a, b in zip(seqs, seqs[1:])))
ssrcs = set(int.from_bytes(p[8:12], 'big') for p in pk)
check('one SSRC', len(ssrcs) == 1, ssrcs)
sr = [p for p in rtcp if len(p) >= 28 and p[1] == 200]
check('RTCP SR received', len(sr) >= 1, len(rtcp))
ses1 = [p for p in rtcp if b'SES1' in p]
check('RTCP APP SES1 with tuner status', len(ses1) >= 1 and b'ver=1.0;src=1;tuner=1,' in ses1[0] and b'pids=0,17,18' in ses1[0],
      ses1[0][:200] if ses1 else '')
check('RTCP SDES CNAME satipd', any(b'satipd' in p and p[1] == 202 for p in rtcp) or any(b'satipd' in p for p in rtcp))

# ---- liveness: RR keeps the session alive, silence drops it and frees the tuner ----
rr = bytes([0x80, 201, 0, 1]) + (0x11223344).to_bytes(4, 'big')
live = []
for _ in range(7):
    cu.sendto(rr, (H, sp + 1))
    drain(1.0, live, [])
check('session alive while RR arrives (7 s): RTP still flowing', len(live) > 500, len(live))
code, _, _ = c1.req('GET_PARAMETER', URL, ['Session: ' + sid])
check('GET_PARAMETER keep-alive 200', code == 200, code)
t0 = time.time(); closed = False
while time.time() - t0 < 14 and not closed:
    drain(0.5, [], [])
    c1.s.setblocking(False)
    try:
        if c1.s.recv(100) == b'':
            closed = True
    except BlockingIOError:
        pass
    except OSError:
        closed = True
    c1.s.setblocking(True); c1.s.settimeout(3)
check('no RR: RTSP connection dropped by the server (<=14 s)', closed)
code, h2, _ = c2.req('SETUP', '%s?%s&pids=0' % (URL, TUNE), ['Transport: RTP/AVP;unicast;client_port=40002-40003'])
check('tuner released after drop: second client SETUP 200', code == 200, code)

code, _, _ = c2.req('TEARDOWN', URL, ['Session: 00000000'])
check('TEARDOWN with a session that is not ours: 454', code == 454, code)
code, h2b, _ = c2.req('SETUP', '%s?%s&pids=0' % (URL, TUNE), ['Transport: RTP/AVP;unicast;client_port=40002-40003'])
code, _, _ = c2.req('TEARDOWN', URL, ['Session: ' + h2b.get('session', '').split(';')[0]])
check('TEARDOWN of the second client 200', code == 200, code)
c3 = Rtsp()
code, h4, _ = c3.req('SETUP', '%s?%s&pids=0' % (URL, TUNE), ['Transport: RTP/AVP;unicast;client_port=40000-40001'])
check('SETUP 200 after the previous owner left', code == 200, code)
sid3 = h4.get('session', '').split(';')[0]
code, _, _ = c3.req('TEARDOWN', URL, ['Session: ' + sid3])
check('TEARDOWN 200', code == 200, code)
code, _, _ = c3.req('SETUP', URL + '?src=1', ['Transport: RTP/AVP;unicast;client_port=40000-40001'])
check('after TEARDOWN the tuner is idle again: 404 without freq', code == 404, code)
c4 = Rtsp()
code, _, b = c4.req('', '', raw='garbage\r\nCSeq: 1\r\n\r\n')
check('garbage request 400', code == 400, code)

# ---- HTTP (the tuner is idle again: the stream starts now) ----
c5 = Rtsp()
code, _, _ = c5.req('SETUP', '%s?%s&pids=0,17' % (URL, TUNE), ['Transport: RTP/AVP;unicast;client_port=40004-40005'])

check('SETUP for the HTTP busy test 200', code == 200, code)
import urllib.request, urllib.error
try:
    urllib.request.urlopen('http://%s:%d/?%s&pids=0' % (H, HP, TUNE), timeout=2)
    check('HTTP stream while RTSP holds the tuner: 503', False, 'got 200')
except urllib.error.HTTPError as e:
    check('HTTP stream while RTSP holds the tuner: 503', e.code == 503, e.code)
c5.req('TEARDOWN', URL)
print('summary: %d failure(s)' % fails)
sys.exit(1 if fails else 0)
PY
echo "== RTSP/RTP/RTCP tests"
python3 -I "$W/client.py" "$RP" "$HP" || FAILED=1
echo "== HTTP tests"
HF=0
TUNE='src=1&freq=11494&pol=h&msys=dvbs2&sr=27500&mtype=8psk&fec=23&ro=35&plts=on'
set +e
curl -s -m 3 -o ts.bin -w '%{http_code}\n' "http://127.0.0.1:$HP/?$TUNE&pids=0,17" > code.txt
set -e
[ "$(cat code.txt)" = "200" ] && echo "PASS HTTP stream 200" || { echo "FAIL HTTP stream 200 ($(cat code.txt))"; HF=1; }
SZ=$(stat -c %s ts.bin)
[ "$SZ" -gt 100000 ] && [ $((SZ % 188)) -eq 0 ] && echo "PASS HTTP stream size $SZ multiple of 188" || { echo "FAIL HTTP size $SZ"; HF=1; }
python3 -I -c "
import sys
d=open(sys.argv[1],'rb').read()
ok=all(d[i]==0x47 for i in range(0,len(d),188))
pids=set(((d[i+1]&0x1f)<<8)|d[i+2] for i in range(0,len(d),188))
print('PASS TS sync on every packet' if ok else 'FAIL TS sync')
print('PASS pids %s' % sorted(pids) if pids<= {0,17} else 'FAIL pids %s' % sorted(pids))
sys.exit(0 if ok and pids<={0,17} else 1)" ts.bin || HF=1
if command -v ffprobe >/dev/null 2>&1; then
  ffprobe -v error -show_entries stream=codec_type -of csv=p=0 ts.bin 2>&1 | head -3 && echo "ffprobe: read the TS (no streams expected from synthetic packets)"
fi
curl -s -D hdr.txt -m 2 -o desc.xml "http://127.0.0.1:$HP/desc.xml"
grep -qi "^X-SATIP-RTSP-Port: $RP" hdr.txt && grep -q "DVBS2-1" desc.xml && echo "PASS /desc.xml with X-SATIP-RTSP-Port and DVBS2-1" || { echo "FAIL desc.xml"; HF=1; }
curl -s -m 2 "http://127.0.0.1:$HP/state.json" | python3 -I -c "import json,sys; d=json.load(sys.stdin); print('PASS state.json', d['ad_0']['adapter'], d['st_0']['clients'])" || { echo "FAIL state.json"; HF=1; }
curl -s -m 2 "http://127.0.0.1:$HP/bandwidth.json" | python3 -I -c "import json,sys; d=json.load(sys.stdin); print('PASS bandwidth.json rx_bytes=%d' % d['rx_bytes'])" || { echo "FAIL bandwidth.json"; HF=1; }
[ "$(curl -s -o /dev/null -w '%{http_code}' -m 2 "http://127.0.0.1:$HP/nope")" = "404" ] && echo "PASS /nope 404" || { echo "FAIL /nope"; HF=1; }
echo "== server log (tail)"; tail -n 6 satipd.log || true
if [ "${FAILED:-0}" = 0 ] && [ "$HF" = 0 ]; then echo "ALL PASSED"; else echo "SOME TESTS FAILED"; exit 1; fi
