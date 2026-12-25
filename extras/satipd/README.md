# satipd

A small SAT>IP-style server for one local DVB-S/S2 tuner on the ALi C3503D (MIPS32, no MMU, Linux 4.4,
DVB API v5, musl static-PIE). It runs over the WireGuard tunnel. Written from scratch; minisatip was
used only as a reference for the protocol details (SDP, SES1, DiSEqC delays).

## Scope

Implemented: RTSP/1.0 over TCP (OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET/SET_PARAMETER as
keep-alive), unicast RTP/UDP with RTCP SR + SDES (CNAME `satipd`) + APP `SES1`, HTTP streaming of raw TS,
`/desc.xml`, `/state.json`, `/bandwidth.json`, DVB-S/S2 tuning with universal LNB and DiSEqC 1.0.

Not implemented (by decision): descrambling/CI, client to other SAT>IP servers, SSDP/UPnP multicast,
IPv6, RTSP interleaved over TCP, multicast RTP, SRT, DVB-T/C, PAUSE (answers 501).

## Files

| file | content |
|---|---|
| `main.c` | options, listeners, epoll loop, 100 ms tick (RTCP, stats, liveness) |
| `conn.h`, `session.c` | connection + session: tuner owner, SAT>IP parameters applied, liveness |
| `rtsp.c` | RTSP parser, methods, SDP, error codes |
| `http.c` | HTTP routes, TS send queue (chunks of blocks), JSON |
| `rtp.c` | RTP (sendmmsg, iovecs into blocks), RTCP SR/SDES/APP |
| `stream.c` | PID set per client, RX pipeline (dvr0 -> block -> consumers) |
| `tuner.c` | tune cache, per-PID reference counts, stats cache |
| `params.c` | URL parameters, name tables, SES1 string |
| `blk.c` | 64 KiB block allocator (mmap) |
| `be_dvb.c` | real backend: frontend0, demux0 per PID, dvr0, DiSEqC 1.0, LNB |
| `be_fake.c` | fake backend for host tests (compiled only with `WITH_FAKE`) |
| `satipd.h`, `util.c` | shared declarations, logging, clock, random |
| `test-host.sh` | host build + tests (fake backend, python RTSP/RTP/RTCP client, curl) |

## Build

Host (with the fake backend, for tests):

    make            # gcc, WITH_FAKE=1
    ./test-host.sh  # builds in /dev/shm/satipd-test, runs everything, prints PASS/FAIL

SDK (MIPS32 musl, no fake backend):

    make CC=<toolchain>/bin/mipsel-linux-musl-gcc \
         CFLAGS="$SDK_CFLAGS" LDFLAGS="$SDK_LDFLAGS $SDK_LDFLAGS_FINAL" \
         STRIP=<toolchain>/bin/mipsel-linux-musl-strip WITH_FAKE=0 OUT=<dir> install

The stripped static-pie binary is about 126 KB. Stack use: deepest path about 12 KB (-fstack-usage: request() ~6 KB with SETUP/DESCRIBE inlined, three struct qparams of ~3 KB) (32 KB user stack in
sdk.conf). Large buffers are `static`, not on the stack.

Install: copy `satipd` into the rootfs overlay (e.g. `/sbin/satipd`) and add a line to `/etc/initd.conf`
(format: one `PATH [ARG...]` per line, no quoting; initd restarts a daemon that exits, at most once a
second, and logs its stderr to /var/log/messages):

    /sbin/satipd -b <WG_IP> -p 554 -P 8875

If `-b` names an address that does not exist yet (WireGuard not up), satipd exits and initd restarts it
every second until it does. Use `-b 0.0.0.0` if that is not wanted.

## Options

| option | default | meaning |
|---|---|---|
| `-p port` | 554 | RTSP |
| `-P port` | 8875 | HTTP |
| `-b ip` | 0.0.0.0 | listen address; also the source address of RTP/RTCP |
| `-a n` | 0 | `/dev/dvb/adapterN` |
| `-L MHz` | 9750 | universal LNB low LO |
| `-H MHz` | 10600 | high LO (`-H 0`: single LO) |
| `-S MHz` | 11700 | LNB switch frequency |
| `-n` | off | no DiSEqC (voltage and 22 kHz tone only) |
| `-A map` | `src` - 1 | virtual satellites, minisatip's `-A`: `SRC[-END]:ADAPTER:POSITION,...` |
| `-c bytes` | 8388608 | HTTP send queue cap (drops and counts beyond it) |
| `-R ms` | 200 | RTCP period |
| `-v`, `-vv` | info | more log |
| `-F`, `-f file` | - | fake backend (host builds only): synthetic TS, or a TS file looped and filtered |

Logs go to stderr (initd collects them).

`src` of a request is 1..64 and names a satellite. Without `-A`, `src` 1..4 are ports 0..3 of a DiSEqC 1.0
switch. `-A` maps satellites (also above 4) to these ports, with SRC and END counted from 0 as in minisatip:
`-A 0-1:0:0,4:0:1,9:0:3` sends `src=1,2` to port 0, `src=5` to 1 and `src=10` to 3. A `src` without a port
fails to tune.

## Protocol details

URL parameters (RTSP SETUP/DESCRIBE/PLAY URL query, or HTTP GET query):
`src` (1..4, DiSEqC position src-1), `freq` (RF MHz, may be fractional), `pol` (h v l r; required with
`freq`), `msys` (dvbs, dvbs2), `sr` (kSym/s, default 27500), `mtype` (qpsk 8psk 16apsk 32apsk), `fec`
(auto 12 23 34 56 78 35 45 89 910 none), `ro` (35 25 20 auto), `plts` (on off auto), `pids`
(all | none | list with ranges `a-b`), `addpids`, `delpids`. Unknown keys are ignored.

- No `pids=` at all with a tuning request: the whole transponder (PID 8192 as a single filter).
- `pids=all` is one demux filter for 8192; individual PIDs are never added to it (no duplicates).
- Each PID has one demux fd, shared by all clients (reference counts in `tuner.c`).
- At most 48 single PIDs (the demux has 48 filters): a longer list is refused with 503; `pids=all` has no limit.
- A SETUP/GET without `freq` on an idle tuner: 404. A tuner held by another client: 503.
- Errors: 400 (bad syntax/CSeq), 404, 454 (session), 455, 461 (multicast), 501 (unknown method), 503.
- DESCRIBE with parameters reports them without tuning.

Tuning: universal LNB, IF = |RF - LO| in kHz. Voltage 13 V (v/l) or 18 V (h/r); 22 kHz tone on high band.
DiSEqC 1.0 committed command `E0 10 38 F0|pos<<2|hi|(h?2:0)`, tone burst A/B by position parity.
Order and delays as in minisatip: voltage, 15 ms, command, 54 ms, burst, 15 ms, tone, 15 ms.
Unchanged position/pol/band: no command, no delay. The release (last client gone) switches voltage and
tone off, so the next tuning sends the command again.

Signal: `FE_READ_STATUS` for lock; `DTV_STAT_SIGNAL_STRENGTH` (relative or dBm: -90..-30 dBm -> 0..255);
`DTV_STAT_CNR` (relative or dB -> 0..15); legacy `FE_READ_SIGNAL_STRENGTH` / `FE_READ_SNR` as fallback.
Stats are refreshed once a second.

RTP: 7 x 188 TS per packet (1316 bytes), PT 33, 90 kHz clock from the monotonic clock, random SSRC and
initial sequence number, one sendmmsg() per batch of up to 32 packets.

RTCP every 200 ms: SR (sender info), SDES (CNAME `satipd`), APP `SES1` with
`ver=1.0;src=..;tuner=1,<level>,<lock>,<quality>,<MHz>,<pol>,<msys>,<mtype>,<pilot>,<ro>,<ksym>,<fec>;pids=<list|all|none>`.
The same string is the SDP `a=fmtp:33`, with `pids=0`.

Session: `Session: <id>;timeout=5`.

Liveness (every 3 s): a session is alive when, since the last check, it had an RTSP request with its
session id (incl. GET_PARAMETER) or an RTCP packet from the client (RTP over UDP). After 3 consecutive
failed checks the session is dropped: PIDs off, UDP closed, tuner released, connection closed. An HTTP
stream is its TCP connection: TCP keepalive with the same numbers (idle 5 s, probe every 3 s, 3 probes),
so a quiet stream (no lock, a silent PID) is kept while the client is there. A TCP connection without a session is closed
after 30 s of inactivity.

HTTP: `GET /?<params>` answers `200 OK` with `Content-Type: video/mp2t`, `Connection: close`, and streams
raw TS until the client goes away or the session is dropped. `/desc.xml` (UPnP device description with
`X_SATIPCAP DVBS2-1`, header `X-SATIP-RTSP-Port`), `/state.json` (ad_0 = tuner, st_0 = clients, queue,
drops), `/bandwidth.json` (rx/tx bytes, RTP packets and drops, HTTP drops).

## Memory

All bulk data is in 64 KiB blocks from `mmap()` (`blk.c`; `malloc` would make 64 KiB into 128 KiB on
musl). When the client goes (or its connection breaks) everything is freed at once: the queue, the RX block, the
unsent data of the socket (RST) and the kernel's DVR ring, which is large only while somebody streams. The interface is `blk_alloc()` / `blk_ref()` / `blk_free()`; the backing can later be replaced
by memory leased from the video driver without touching the rest.

RX: `dvr0` is read straight into a block. HTTP clients get (block, offset, length) chunks and send them
with `writev()` from the block; RTP clients get iovecs into the block (12-byte header from a small array,
1316 bytes from the block) and `sendmmsg()`. The only copy is the RTP remainder (< 1316 bytes) at a block
rotation, once per 64 KiB. A block is freed after the last chunk that references it is sent.

HTTP send queue: capped by `-c` (8 MiB default) and by memory: 2 MiB of the Normal zone always stay free (`nomem_bytes`); beyond it TS is dropped and counted (`http_dropped`).
RTP: a full socket buffer drops packets (UDP), counted in `rtp_drops`.

Per-connection memory: about 16 KiB (two 8193-entry PID arrays in `struct stream`), allocated only while
the connection exists. Request PID lists are bitmaps.

## Tests

`./test-host.sh` runs a fake-backend server and checks:
- RTSP: OPTIONS (Public), DESCRIBE (SDP fmtp), DESCRIBE without params, PLAY without session (454),
  PAUSE (501), SETUP without freq on idle tuner (404), multicast (461), missing client_port (400),
  SETUP (200, session, server_port), second client (503), OPTIONS while busy, PLAY (200), wrong session.
- RTP: V=2, PT 33, 1316-byte payload, sync bytes in all 7 TS packets, only the wanted PIDs, consecutive
  sequence numbers, one SSRC.
- RTCP: SR, APP SES1 with the tuner string and pids, SDES CNAME.
- Liveness: RR every second keeps the session and the RTP flow for 7 s; then silence: the server drops
  the connection within 14 s; the tuner is released (another client gets 200).
- TEARDOWN (200), idle again (404), garbage request (400).
- HTTP: stream 200 with a multiple of 188 bytes, sync bytes, PIDs 0/17 only; desc.xml header and
  DVBS2-1; state.json and bandwidth.json parse; /nope 404; stream while RTSP holds the tuner: 503.
- ffprobe is run on the captured TS when installed (informational).

Last run: all 43 checks PASS. The RTSP part takes about 25 s (liveness).

Not tested here: the real frontend (no hardware in the test), a MIPS run (no emulator in this setup),
and interop with real SAT>IP clients (VLC, Kodi, TVHeadend).

## Open issues

- DVB details are from the API and the minisatip reference, not yet checked on the box: DTV_STAT scales
  on the s3505 (the level/CNR mapping), the DTV_FREQUENCY unit for satellite (kHz IF assumed), DiSEqC burst use.
  (`pid=8192` is handled by ali-dmx: all packets to the ring.)
- `pids=` lists longer than about 400 characters are reported as `all` in SES1.
- Only one client at a time (second: 503). The data structures are per connection (`struct conn`, `struct
  stream`), so a second client on the same transponder can be added later.
- HTTP error answers are sent in one go (no queue); a stuck client is dropped by the liveness check.
