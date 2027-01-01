/* proto.h: pvrd's control socket and its line protocol (shared by pvrd and the pvr client).
 *
 * A UNIX stream socket (PVRD_SOCK, mode 0600: root only), up to PVRD_CLIENTS clients.  Text lines, '\n' terminated,
 * at most PVRD_LINE_MAX bytes with the newline, in both directions.
 *   request:  WORD [ARG...]\n
 *   reply:    zero or more data lines "+ ...", then exactly one final line "ok ..." or "err ..."
 *   event:    "event ..." (only on a connection that asked for "events"; may come between the lines of a reply)
 * A final line "ok stream ..." keeps the connection open for events (pvr reads until Ctrl-C).
 * "stop" gets its final line when the file is complete (the cache is written first): the later lines of that
 * connection wait for it; the other connections are served meanwhile.
 *
 * Requests (numbers: decimal or 0x hex; [] = optional):
 *   record FILE PID[,PID...] [cache=KB] [limit=N[s|K|M|G]] [pmt=PID]
 *        starts a recording, one at a time.  FILE: absolute path, created now (O_EXCL, mode 0644): an existing file is
 *        an error.  A FILE with blanks is written in "..."; other bytes are taken as they are (UTF-8).  PID: the PIDs to record (one demux filter each).  pvrd adds PAT (0) itself, the PMTs (from the PAT,
 *        or pmt=PID) and the PCR PIDs of those PMTs, so the file plays in aliplayerd.  cache=KB: 256..8192, default
 *        6144, capped by free memory.  limit=Ns: stop after N seconds; limit=N[K|M|G] (or plain N): stop after N
 *        bytes, rounded down to whole packets.   -> ok record FILE
 *   stop
 *        ends the recording: filters closed, cache written, fdatasync, file closed.
 *        -> ok stop bytes=N sec=S drops=D      (err stop: write error: TEXT; bytes=.. when the disk failed)
 *   status
 *        + state=idle|recording|stopping|error   + file=   + bytes_written=   + bytes_cached=   + cache_kb_used=
 *        + cache_kb_max=   + drops=   + cc_errors=   + bitrate_kbps=   + disk_write_kbps=   + overflows=
 *        + sync_errors=   + pids=   + sec=   + mem_avail_kb=        -> ok status
 *   add_pid PID | del_pid PID
 *        change the PIDs of the running recording.  PAT, PMTs and PCR PIDs cannot be removed.  -> ok add_pid 0x0100
 *   events [on|off]          asynchronous events on this connection   -> ok stream events  |  ok events off
 *   help
 *
 * Events (the text after "event "):
 *   record_started FILE
 *   record_stopped FILE bytes=N sec=S drops=D reason=stop|limit|eof|error
 *   cache level=PCT          the cache passed 50, 75 or 90% of its limit (re-armed at 40, 65, 80%)
 *   disk_slow write_kbps=W in_kbps=I     the cache stayed at least half full for 2 s: the disk does not keep up
 *   mem_low avail_kb=N cache_kb=M        at the start: the recording got less cache than asked for (memory)
 *   (a write or sync error on the disk ends the recording at once, with no second try: the cache is lost (drops=):
 *    "error write FILE: TEXT", then record_stopped reason=error; status then shows last_reason / last_error)
 *   error TEXT               write/read error, dvr0 overflow (TS lost), PID not recorded, out of memory, ...
 */
#ifndef PVRD_PROTO_H
#define PVRD_PROTO_H

#ifndef PVRD_SOCK
#define PVRD_SOCK	"/run/pvrd.sock"	/* override with -D on the build line (host tests) */
#endif
#define PVRD_LINE_MAX	384			/* longest request or reply line, with the newline */
#define PVRD_CLIENTS	4			/* connections at once; the next one gets "err too many clients" */

/* ../common/ctl.c */
#define CTL_LINE_MAX	PVRD_LINE_MAX
#define CTL_MAX		PVRD_CLIENTS
#define CTL_FMT_H	"fmt.h"
#define CTL_VFMT	vfmt

#endif
