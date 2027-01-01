#!/usr/bin/env python3
# capture.py SERVER DIR MHz:pol:ksym:s2:mod ... : the tables of each transponder (PAT, NIT, SDT/BAT, all PMTs) from a
# SAT>IP server into DIR/cap_<MHz><pol>.ts, for satscan.  Run with python3 -I.
import sys, time, urllib.request


def grab(url, seconds):
    data = bytearray()
    try:
        with urllib.request.urlopen(url, timeout=6) as r:
            end = time.time() + seconds
            while time.time() < end:
                chunk = r.read1(65536)
                if not chunk:
                    break
                data += chunk
    except OSError:
        pass
    return bytes(data[:len(data) // 188 * 188])


def pmt_pids(ts):
    for i in range(0, len(ts), 188):
        p = ts[i:i + 188]
        if p[0] != 0x47 or p[1] & 0x1F or p[2] or not p[1] & 0x40 or not p[3] & 0x10:
            continue
        at = 4 + (1 + p[4] if p[3] & 0x20 else 0)
        s = p[at + 1 + p[at]:]
        if len(s) < 8 or s[0] != 0:
            continue
        end = ((s[1] & 0x0F) << 8 | s[2]) + 3 - 4
        return sorted({(s[j + 2] & 0x1F) << 8 | s[j + 3] for j in range(8, min(end, len(s) - 3), 4) if s[j] | s[j + 1]})
    return []


def main():
    server, out = sys.argv[1], sys.argv[2]
    for spec in sys.argv[3:]:
        mhz, pol, ksym, s2, mod = spec.split(":")
        base = "http://%s/?src=1&freq=%s&pol=%s&sr=%s&msys=%s%s&pids=" % (
            server, mhz, pol, ksym, "dvbs2" if s2 == "1" else "dvbs", "&mtype=8psk" if mod == "1" else "")
        first = grab(base + "0,16,17", 14)
        pmts = pmt_pids(first)
        second = grab(base + "0," + ",".join(map(str, pmts)), 5) if pmts else b""
        open("%s/cap_%s%s.ts" % (out, mhz, pol), "wb").write(first + second)
        print("%s %s: %d services, %d + %d KB" % (mhz, pol, len(pmts), len(first) >> 10, len(second) >> 10), flush=True)


main()
