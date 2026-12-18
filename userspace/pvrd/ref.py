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
    return out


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
