# lgref.py: Python reference for logofetch (test side only, not built into the box).  Stdlib only (zlib), so it does
# not share code with the C decoder.  Run with python3 -I.  Used by palgen.py (common palette) and ref.py (pixels).
# The rules here are the ones the C code implements:
#  - PNG: palette colour type 3, bit depth 1/2/4/8, no interlace, 320x240 only (other sizes are not logos for us).
#  - 2x2 box filter over the 4 source pixels (r,g,b,a): A = sum a; A < 512 (mean alpha < 128) -> transparent (index 0);
#    else colour = (sum(c*a) + A//2) // A per channel (alpha-weighted, rounded half up), then the nearest of the 15
#    palette colours (squared RGB distance, lowest index wins ties) gives index 1..15.
#  - canvas 160x120 (2x2 box) and 80x60 (4x4 box, mean alpha < 128 -> 0); plate for dark logos (see prepare()).
#  - crop = bounding box of the non-zero indices; the file holds both sizes (build_file).
import zlib, struct

def png_pixels(data):
    """-> (w, h, rows) with rows[y][x] = (palette index, r, g, b, alpha); raises ValueError on anything odd."""
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('no PNG signature')
    p = 8; ihdr = None; plte = None; trns = b''; idat = []
    while True:
        if p + 8 > len(data): raise ValueError('truncated chunk header')
        n, = struct.unpack('>I', data[p:p+4]); t = data[p+4:p+8]
        if p + 12 + n > len(data): raise ValueError('chunk past end')
        body = data[p+8:p+8+n]; p += 12 + n
        if t == b'IHDR': ihdr = struct.unpack('>IIBBBBB', body)
        elif t == b'PLTE': plte = body
        elif t == b'tRNS': trns = body
        elif t == b'IDAT': idat.append(body)
        elif t == b'IEND': break
    if ihdr is None or plte is None or not idat: raise ValueError('missing chunk')
    w, h, bd, ct, comp, flt, il = ihdr
    if (w, h, ct, il) != (320, 240, 3, 0) or bd not in (1, 2, 4, 8) or comp or flt: raise ValueError('unsupported %r' % (ihdr,))
    if len(plte) % 3 or len(plte) > 768: raise ValueError('bad PLTE')
    raw = zlib.decompressobj().decompress(b''.join(idat), w * h + h + 16)
    stride = (w * bd + 7) // 8
    if len(raw) != h * (stride + 1): raise ValueError('bad inflated size %d' % len(raw))
    prev = bytearray(stride); rows = []
    for y in range(h):
        f = raw[y*(stride+1)]; line = bytearray(raw[y*(stride+1)+1:(y+1)*(stride+1)])
        for x in range(stride):
            a = line[x-1] if x else 0; b = prev[x]; c = prev[x-1] if x else 0
            if f == 0: pass
            elif f == 1: line[x] = (line[x] + a) & 255
            elif f == 2: line[x] = (line[x] + b) & 255
            elif f == 3: line[x] = (line[x] + (a + b) // 2) & 255
            elif f == 4:
                pp = a + b - c; pa, pb, pc = abs(pp - a), abs(pp - b), abs(pp - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[x] = (line[x] + pr) & 255
            else: raise ValueError('filter %d' % f)
        idx = []
        per = 8 // bd
        for x in range(w):
            byte = line[x // per] if bd < 8 else line[x]
            if bd < 8:
                sh = 8 - bd * (x % per + 1); idx.append((byte >> sh) & ((1 << bd) - 1))
            else: idx.append(byte)
        rows.append([(i, plte[3*i], plte[3*i+1], plte[3*i+2], trns[i] if i < len(trns) else 255) if 3*i+2 < len(plte) else (i, 0, 0, 0, 0) for i in idx])
        prev = line
    return w, h, rows

def scale(rows, pal):
    """320x240 -> 160x120 per the rule above; returns 160x120 list of palette indices (0 = transparent)."""
    out = []
    for y in range(0, 240, 2):
        r0, r1 = rows[y], rows[y+1]; line = []
        for x in range(0, 320, 2):
            px = (r0[x], r0[x+1], r1[x], r1[x+1])
            A = sum(p[4] for p in px)
            if A < 512: line.append(0); continue
            col = [(sum(p[1+k] * p[4] for p in px) + A // 2) // A for k in range(3)]
            best = min(range(len(pal)), key=lambda i: (sum((col[k] - pal[i][k]) ** 2 for k in range(3)), i))
            line.append(best + 1)
        out.append(line)
    return out

def crop(canvas):
    """bounding box of the non-zero indices -> (x0, y0, w, h, cropped rows) or None."""
    ys = [y for y, r in enumerate(canvas) if any(r)]
    if not ys: return None
    xs = [x for r in canvas for x, v in enumerate(r) if v]
    x0, x1 = min(xs), max(xs); y0, y1 = ys[0], ys[-1]
    return x0, y0, x1 - x0 + 1, y1 - y0 + 1, [r[x0:x1+1] for r in canvas[y0:y1+1]]

def packed(rowsc):
    """4-bit indices, row-major, high nibble first, one byte stream for the whole crop (pad nibble 0)."""
    flat = [v for r in rowsc for v in r]
    if len(flat) % 2: flat.append(0)
    return bytes((flat[i] << 4) | flat[i+1] for i in range(0, len(flat), 2))

def parse_palette(path):
    import re
    txt = open(path).read()
    body = re.search(r'logo_pal\[16\]\s*=\s*\{(.*?)\};', txt, re.S).group(1)
    vals = [((v >> 16) & 255, (v >> 8) & 255, v & 255) for v in (int(m, 16) for m in re.findall(r'0x([0-9A-Fa-f]{8})', body))][1:]
    assert len(vals) == 15, len(vals)
    return vals

# ---- second picture (80x60, 4x4 box from the original) and the plate; the same rules as png.c / lgenc.c ----
BG = (20, 28, 40)

def scale80(rows, pal):
    out = []
    for y in range(0, 240, 4):
        line = []
        for x in range(0, 320, 4):
            px = [rows[y + j][x + i] for j in range(4) for i in range(4)]
            A = sum(p[4] for p in px)
            if A < 2048: line.append(0); continue
            col = [(sum(p[1+k] * p[4] for p in px) + A // 2) // A for k in range(3)]
            best = min(range(len(pal)), key=lambda i: (sum((col[k] - pal[i][k]) ** 2 for k in range(3)), i))
            line.append(best + 1)
        out.append(line)
    return out

def _luma(c):
    return 299 * c[0] + 587 * c[1] + 114 * c[2]

def plate_index(pal):
    best = 1; bl = -1
    for k in range(1, 16):
        l = _luma(pal[k - 1])
        if l > bl: bl = l; best = k
    return best

def lost(idx, pal):
    c = pal[idx - 1]
    return (c[0] - BG[0]) ** 2 + (c[1] - BG[1]) ** 2 + (c[2] - BG[2]) ** 2 < 3600 and _luma(c) >= _luma(BG)

def prepare(canvas, fw, fh, margin, r, pal):
    """plate in place when 40% or more of the opaque pixels are lost on the panel; returns True when plated"""
    opaque = [(x, y) for y in range(fh) for x in range(fw) if canvas[y][x]]
    if not opaque: return False
    nl = sum(1 for x, y in opaque if lost(canvas[y][x], pal))
    if nl * 100 < 40 * len(opaque): return False
    x0 = min(x for x, _ in opaque); x1 = max(x for x, _ in opaque)
    y0 = min(y for _, y in opaque); y1 = max(y for _, y in opaque)
    X0 = max(0, x0 - margin); Y0 = max(0, y0 - margin)
    X1 = min(fw - 1, x1 + margin); Y1 = min(fh - 1, y1 + margin)
    pi = plate_index(pal)
    for y in range(Y0, Y1 + 1):
        for x in range(X0, X1 + 1):
            dx = min(x - X0, X1 - x); dy = min(y - Y0, Y1 - y)
            if canvas[y][x]: continue
            if dx < r and dy < r:
                a = 2 * r - 2 * dx - 1; b = 2 * r - 2 * dy - 1
                if a * a + b * b > 4 * r * r: continue
            canvas[y][x] = pi
    return True

def picture_tokens(canvas, fw, fh):
    """(box x0,y0,w,h, token bytes) of the crop of canvas (rows of indices), or None when empty"""
    pts = [(x, y) for y in range(fh) for x in range(fw) if canvas[y][x]]
    if not pts: return None
    x0 = min(x for x, _ in pts); x1 = max(x for x, _ in pts)
    y0 = min(y for _, y in pts); y1 = max(y for _, y in pts)
    w = x1 - x0 + 1; h = y1 - y0 + 1
    flat = [canvas[y][x] for y in range(y0, y1 + 1) for x in range(x0, x1 + 1)]
    out = bytearray(); i = 0
    while i < len(flat):
        v = flat[i]; r = 1
        while i + r < len(flat) and r < 16 and flat[i + r] == v: r += 1
        out.append((v << 4) | (r - 1)); i += r
    return x0, y0, w, h, bytes(out)

def build_file(c160, c80, full):
    """the .lg bytes, as lgenc.c lg_build: entries 160 (code 0, first) and 80 (code 1)"""
    pics = []
    if full:
        t = picture_tokens(c160, 160, 120)
        if t is None: return None
        pics.append((0,) + t)
    t = picture_tokens(c80, 80, 60)
    if t is None: return None
    pics.append((1,) + t)
    hdr = bytearray(b'LG\x02' + bytes([len(pics)]))
    for code, x0, y0, w, h, data in pics:
        hdr += bytes([code, x0, y0, w, h, len(data) & 255, len(data) >> 8])
    return bytes(hdr + b''.join(p[5] for p in pics))

def decode_lg2(b, small):
    """Python decoder of the two-picture file; returns the frame (rows) or None when that size is not in it"""
    if len(b) < 4 or b[:3] != b'LG\x02': raise ValueError('header')
    n = b[3]
    if n not in (1, 2) or len(b) < 4 + 7 * n: raise ValueError('count')
    fw, fh = (80, 60) if small else (160, 120)
    off = 4 + 7 * n
    for i in range(n):
        e = b[4 + 7 * i: 11 + 7 * i]
        plen = e[5] | (e[6] << 8)
        if e[0] == small:
            x0, y0, w, h = e[1], e[2], e[3], e[4]
            if w < 1 or h < 1 or x0 + w > fw or y0 + h > fh: raise ValueError('geometry')
            if off + plen > len(b): raise ValueError('data')
            data = b[off:off + plen]
            cv = [[0] * fw for _ in range(fh)]
            pos = 0; j = 0; total = w * h
            while pos < total:
                if j >= len(data): raise ValueError('truncated')
                t = data[j]; j += 1
                run = (t & 15) + 1
                if run > total - pos: raise ValueError('run')
                for _ in range(run):
                    cv[y0 + pos // w][x0 + pos % w] = t >> 4; pos += 1
            if j != len(data): raise ValueError('trailing')
            return cv
        off += plen
    return None
