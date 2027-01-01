#!/usr/bin/env python3
# ref.py - the reference of pvrd's recording, for sock_test.sh (run with python3 -I).  It repeats the recorder's
# rules on a TS file, packet by packet: the PIDs asked for, PAT (0), the PMTs listed in the PAT (and the PMT given
# with pmt=), the PCR PID of each PMT; the file starts with the packet that completes the first PAT and its PMTs.
#   ref.py cmp SRC OUT [prefix] [pmt=PID] PID...   exit 0 when OUT holds exactly the reference packets (with prefix:
#                                         the first ones of them, for a limit); prints the counts
#   ref.py cc OUT                         prints the continuity gaps of OUT (the packets the counter says are missing)
import sys


def payload(p):
    afc = (p[3] >> 4) & 3
    if not afc & 1:
        return None
    off = 4
    if afc & 2:
        if p[4] > 183:
            return None
        off = 5 + p[4]
    return off if off < 188 else None


def section(p, tid):
    if not p[1] & 0x40:
        return None
    off = payload(p)
    if off is None:
        return None
    sec = off + 1 + p[off]
    if sec + 8 > 188 or p[sec] != tid:
        return None
    n = ((p[sec + 1] & 0x0F) << 8) | p[sec + 2]
    if n < 9 or sec + 3 + n > 188:
        return None
    return sec, n


def pat(p):
    s = section(p, 0)
    if s is None:
        return None
    sec, n = s
    end = sec + 3 + n - 4
    out = []
    q = sec + 8
    while q + 4 <= end:
        if (p[q] << 8) | p[q + 1]:
            out.append(((p[q + 2] & 0x1F) << 8) | p[q + 3])
        q += 4
    return out[:8]


def pmt_pcr(p):
    s = section(p, 2)
    if s is None or s[1] < 13:
        return None
    sec = s[0]
    return ((p[sec + 8] & 0x1F) << 8) | p[sec + 9]


def pmt_streams(p):
    s = section(p, 2)
    if s is None or s[1] < 9:
        return None
    sec, n = s
    end = sec + 3 + n - 4
    q = sec + 12 + (((p[sec + 10] & 0x0F) << 8) | p[sec + 11])
    out = []
    while q + 5 <= end:
        out.append((p[q], ((p[q + 1] & 0x1F) << 8) | p[q + 2]))
        q += 5 + (((p[q + 3] & 0x0F) << 8) | p[q + 4])
    return out


def pes_at(p):
    off = payload(p)
    if off is None or not p[1] & 0x40 or p[off:off + 3] != b"\0\0\x01":
        return None
    return off


def pts_of(p):
    off = pes_at(p)
    if off is None or off + 14 > 188 or not p[off + 7] & 0x80:
        return None
    b = p[off + 9:off + 14]
    return ((b[0] >> 1) & 7) << 30 | b[1] << 22 | (b[2] >> 1) << 15 | b[3] << 7 | b[4] >> 1


def is_key(p, vtype):
    if not p[1] & 0x40:
        return False
    if (p[3] & 0x20) and p[4] and (p[5] & 0x40):
        return True
    off = pes_at(p)
    if off is None or off + 9 > 188:
        return False
    for i in range(off + 9 + p[off + 8], 185):
        if p[i:i + 3] != b"\0\0\x01":
            continue
        t = p[i + 3]
        if vtype == 0x1B:
            if t & 0x1F in (5, 7):
                return True
            if t & 0x1F == 1:
                return False
        elif vtype == 0x24:
            t = (t >> 1) & 0x3F
            if t in (32, 33) or 16 <= t <= 21:
                return True
            if t < 10:
                return False
        elif t in (0xB3, 0xB8):
            return True
        elif t == 0:
            return False
    return False


def from_key(packets, pmt_user):
    """the picture from its first key frame, the other streams of the programme from that time on (no time limit:
    the test sources are read in far less than the recorder waits)"""
    pmt, video, vtype, others, keyed, key, opened, everything, out = pmt_user, 0, 0, None, False, None, set(), False, []
    for p in packets:
        pid = ((p[1] & 0x1F) << 8) | p[2]
        if everything:
            out.append(p)
            continue
        if pid == 0 or pid == pmt:
            if pid == 0 and not pmt and pat(p):
                pmt = pat(p)[0]
            elif pid == pmt and others is None and pmt_streams(p) is not None:
                st = pmt_streams(p)
                vid = [(t, e) for t, e in st if t in (1, 2, 0x1B, 0x24)]
                vtype, video = vid[0] if vid else (0, 0)
                others = {e for _, e in st if e != video}
                everything = not video
            out.append(p)
            continue
        if not keyed:
            if video and pid == video and (p[3] & 0xC0 or is_key(p, vtype)):
                if p[3] & 0xC0:
                    everything = True
                else:
                    keyed, key = True, pts_of(p)
                out.append(p)
            continue
        if pid == video or pid not in others or pid in opened:
            out.append(p)
        elif p[1] & 0x40:
            t = pts_of(p)
            if t is None or key is None or not (t - key) & (1 << 32):
                opened.add(pid)
                out.append(p)
    return out


def expected(data, user, pmt_user=0):
    keep = set(user) | {0}
    if pmt_user:
        keep.add(pmt_user)
    pat_seen, pmts, seen, gate, out = False, [], set(), False, []
    for i in range(0, len(data) - 187, 188):
        p = data[i:i + 188]
        if p[0] != 0x47:
            continue
        pid = ((p[1] & 0x1F) << 8) | p[2]
        if pid not in keep:
            continue
        if pid == 0:
            if p[1] & 0x40:
                lst = pat(p)
                if lst is not None:
                    pat_seen, pmts = True, lst
                    keep.update(lst)
        elif (p[1] & 0x40) and (pid == pmt_user or pid in pmts):
            pcr = pmt_pcr(p)
            if pcr is not None:
                seen.add(pid)
                if pcr not in (0x1FFF, 0):
                    keep.add(pcr)
        if not gate:
            if not (pat_seen and all(x in seen for x in pmts)):
                continue
            gate = True
        out.append(p)
    return from_key(out, pmt_user or (pmts[0] if pmts else 0))


def cc_gaps(data):
    last, gaps, total = {}, {}, 0
    for i in range(0, len(data) - 187, 188):
        p = data[i:i + 188]
        if p[0] != 0x47:
            total += 1000000
            continue
        pid = ((p[1] & 0x1F) << 8) | p[2]
        if pid == 0x1FFF or payload(p) is None:
            continue
        cc = p[3] & 15
        discont = (p[3] & 0x20) and p[4] > 0 and (p[5] & 0x80)
        if pid in last and not discont and cc != last[pid] and cc != (last[pid] + 1) & 15:
            gaps[pid] = gaps.get(pid, 0) + ((cc - last[pid] - 1) & 15)
            total += 1
        last[pid] = cc
    return total, gaps


def main():
    mode = sys.argv[1]
    if mode == "cc":
        with open(sys.argv[2], "rb") as f:
            total, gaps = cc_gaps(f.read())
        print("cc_gap_events=%d lost_estimate=%d per_pid=%s" % (total, sum(gaps.values()),
              {hex(k): v for k, v in sorted(gaps.items())}))
        return 0
    src, out = sys.argv[2], sys.argv[3]
    rest = sys.argv[4:]
    prefix = bool(rest) and rest[0] == "prefix"
    if prefix:
        rest = rest[1:]
    pmt = 0
    if rest and rest[0].startswith("pmt="):
        pmt = int(rest[0][4:], 0)
        rest = rest[1:]
    pids = [int(x, 0) for x in rest]
    with open(src, "rb") as f:
        exp = expected(f.read(), pids, pmt)
    with open(out, "rb") as f:
        got_b = f.read()
    got = [got_b[i:i + 188] for i in range(0, len(got_b), 188)]
    ref_b = b"".join(exp)
    if prefix:
        ref_b = ref_b[:len(got_b)]
    same = got_b == ref_b and len(got_b) % 188 == 0
    print("ref_pkts=%d out_pkts=%d out_bytes=%d same=%d" % (len(exp), len(got), len(got_b), int(same)))
    return 0 if same else 1


if __name__ == "__main__":
    sys.exit(main())
