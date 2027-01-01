# ref.py: independent reference for logofetch (test side).  Python -I, stdlib only.  It parses the TS itself, reads the
# channel map with the sqlite3 module (not the C parser), scales the pictures with lgref.py and writes the .lg bytes
# the same way the rules in logofetch.c say.  Then it compares: the map, the set of files, every file byte for byte,
# and every file decoded back to its canvas by the Python decoder.
# Usage: python3 -I ref.py TS DB C_OUT_DIR C_STDOUT_FILE PALETTE_H [--limit-bytes N]
import sys, os, re, sqlite3, json, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lgref

PID_PICS = 4155
PAT = re.compile(rb'/channelFnImage/\d/\d/\d/(\d{1,9})\.png')
ADDR = re.compile(rb'"dvb":"dvb://([0-9A-Fa-f]{1,4})\.([0-9A-Fa-f]{1,4})\.([0-9A-Fa-f]{1,4})"')

def pes_list(path):
    """picture PES packets in stream order (PUSI starts a PES; the same rule as the C code)."""
    data = open(path, 'rb').read()
    out = []; cur = None
    for i in range(len(data) // 188):
        p = data[i*188:(i+1)*188]
        if p[0] != 0x47 or p[1] & 0x80: continue
        pid = ((p[1] & 0x1F) << 8) | p[2]
        if pid != PID_PICS: continue
        if not (p[3] & 0x10): continue
        off = 4
        if p[3] & 0x20:
            if p[4] > 183: continue
            off = 5 + p[4]
        if p[1] & 0x40:
            if cur is not None: out.append(bytes(cur))
            cur = bytearray()
        if cur is not None: cur += p[off:]
    if cur is not None: out.append(bytes(cur))
    return out

def db_map(db):
    """channelId -> (onid, tsid, sid) from the rows whose uris hold a dvb address (sqlite3 reads the pages)"""
    con = sqlite3.connect('file:%s?mode=ro&immutable=1' % db, uri=True)
    m = {}
    for cid, uris in con.execute('select channelId, uris from channels'):
        if not uris: continue
        mm = ADDR.search(uris.encode('utf-8', 'replace'))
        if mm and cid not in m:
            m[cid] = tuple(int(g, 16) for g in mm.groups())
    return m

def cost(size, namelen):
    return ((size + 3) // 4 * 4) + 68 * ((size + 4095) // 4096) + 40 + namelen + 68

def main():
    ts, db, cdir, cout, palh = sys.argv[1:6]
    limit = int(sys.argv[6]) if len(sys.argv) > 6 else 4 << 20
    pal = lgref.parse_palette(palh)
    cres = open(cout).read().split('\n')
    n_pre = None; cmap = set()
    for ln in cres:
        if ln.startswith('ready_after_pes '): n_pre = int(ln.split()[1])
        if ln.startswith('map '):
            _, a, b, c, d = ln.split(); cmap.add((int(a), int(b), int(c), int(d)))
    refmap = db_map(db)
    ok = True
    rmap = {(cid,) + v for cid, v in refmap.items()}
    print('map: C %d entries, reference %d, same set: %s' % (len(cmap), len(rmap), cmap == rmap))
    if cmap != rmap:
        ok = False
        print('  only C:', sorted(cmap - rmap)[:5], ' only reference:', sorted(rmap - cmap)[:5])
    pes = pes_list(ts)
    print('picture PES packets in stream: %d; C saw %s before the map' % (len(pes), n_pre))
    after = pes[n_pre:] if n_pre is not None else pes
    seen = set(); services = {}; bad = 0; nopic = 0; unmapped = 0; dup = 0; plates = []
    for p in after:
        m = PAT.search(p[:300])
        if not m: nopic += 1; continue
        cid = int(m.group(1))
        if cid not in refmap: unmapped += 1; continue
        if cid in seen:
            break                       # a second picture of a seen channel: the round is complete
        seen.add(cid)
        onid, tsid, sid = refmap[cid]
        if (tsid, sid) in services: dup += 1; continue
        st = p.find(b'\x89PNG\r\n\x1a\n')
        try:
            if st < 0: raise ValueError('no PNG')
            w, h, rows = lgref.png_pixels(p[st:])
            c160 = lgref.scale(rows, pal)
            c80 = lgref.scale80(rows, pal)
            pl1 = lgref.prepare(c160, 160, 120, 3, 3, pal)
            pl2 = lgref.prepare(c80, 80, 60, 2, 2, pal)
            if not any(any(r) for r in c80): raise ValueError('empty')
            full = lgref.build_file(c160, c80, True)
            if full is None:
                full = lgref.build_file(c160, c80, False)
            small = lgref.build_file(c160, c80, False)
        except ValueError:
            bad += 1; continue
        services[(tsid, sid)] = (cid, full, c160, c80, pl1, pl2)
        if pl1 or pl2: plates.append((cid, tsid, sid, pl1, pl2))
    print('reference: services %d, seen %d, bad %d, dup %d, unmapped %d, no-name %d, plated %d' % (len(services), len(seen), bad, dup, unmapped, nopic, len(plates)))
    got = set(f for f in os.listdir(cdir) if f.endswith('.lg'))
    want = set('%d_%d.lg' % k for k in services)
    print('files: C %d, reference %d, same set: %s' % (len(got), len(want), got == want))
    if got != want:
        ok = False
        print('  only C:', sorted(got - want)[:5], ' only reference:', sorted(want - got)[:5])
    diff = 0; dec_bad = 0; total = 0
    for (tsid, sid), (cid, data, c160, c80, pl1, pl2) in services.items():
        name = '%d_%d.lg' % (tsid, sid)
        if name not in got: continue
        cb = open(os.path.join(cdir, name), 'rb').read()
        total += len(cb)
        if cb != data:
            diff += 1
            if diff <= 5: print('  DIFF', name, 'C', len(cb), 'ref', len(data))
        try:
            if lgref.decode_lg2(cb, 0) != c160 or lgref.decode_lg2(cb, 1) != c80: dec_bad += 1
        except ValueError as e:
            dec_bad += 1
            print('  decode error', name, e)
    print('bytes equal to reference: %d of %d files; decoded frames not equal: %d; total bytes %d' % (len(want) - diff, len(want), dec_bad, total))
    if diff or dec_bad: ok = False
    cs = sum(cost(os.path.getsize(os.path.join(cdir, f)), len(f)) for f in got)
    ref_cost = sum(cost(len(services[k][1]), len('%d_%d.lg' % k)) for k in services)
    print('directory cost: C %d, reference %d (limit %d)' % (cs, ref_cost, limit))
    print('RESULT', 'PASS' if ok else 'FAIL')
    return 0 if ok else 1

if __name__ == '__main__':
    sys.exit(main())
