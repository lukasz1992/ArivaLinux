# palgen.py: computes the 15-colour common palette from the captured pictures and writes logopal.h.
# Usage: python3 -I palgen.py OUT_HEADER PNG_DIR   (PNG_DIR: the 197 channel pictures, read only)
# Weighted k-means on the alpha-weighted colours of all opaque 160x120 pixels; deterministic (farthest-point start).
import sys, os, glob, collections
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lgref
K = 15
def main(out, src):
    cnt = collections.Counter(); files = sorted(glob.glob(os.path.join(src, '*.png')))
    dummy = [(0, 0, 0)] * K
    rows_all = []
    for f in files:
        w, h, rows = lgref.png_pixels(open(f, 'rb').read())
        # the palette is not known yet: scale with a placeholder, then collect the colours before the 2x2 mapping
        for y in range(0, 240, 2):
            for x in range(0, 320, 2):
                px = (rows[y][x], rows[y][x+1], rows[y+1][x], rows[y+1][x+1])
                A = sum(p[4] for p in px)
                if A < 512: continue
                cnt[tuple((sum(p[1+k] * p[4] for p in px) + A // 2) // A for k in range(3))] += 1
    pts = list(cnt.items())
    # farthest-point start (weight x squared distance), then Lloyd iterations
    cen = [max(pts, key=lambda t: t[1])[0]]
    while len(cen) < K:
        def dmin(c): return min(sum((c[k] - e[k]) ** 2 for k in range(3)) for e in cen)
        cen.append(max(pts, key=lambda t: (t[1] * dmin(t[0]), t[0]))[0])
    for it in range(40):
        acc = [[0, 0, 0, 0] for _ in range(K)]
        for c, n in pts:
            j = min(range(K), key=lambda i: (sum((c[k] - cen[i][k]) ** 2 for k in range(3)), i))
            for k in range(3): acc[j][k] += c[k] * n
            acc[j][3] += n
        new = [tuple((a[k] + a[3] // 2) // a[3] for k in range(3)) if a[3] else cen[i] for i, a in enumerate(acc)]
        if new == cen: break
        cen = new
    se = 0; n = 0
    for c, k in pts:
        se += k * min(sum((c[j] - e[j]) ** 2 for j in range(3)) for e in cen); n += k
    print('colours %d pixels %d rms error %.2f (over opaque pixels)' % (len(pts), n, (se / n) ** 0.5), file=sys.stderr)
    with open(out, 'w') as f:
        f.write('/* logopal.h: the 15 colours of every logo (logo_pal[1..15]; [0] = transparent).  Made by palgen.py from\n')
        f.write(' * the %d captured pictures (weighted k-means, alpha-weighted 2x2 colours).  Shared by logofetch and the app. */\n' % len(files))
        f.write('#ifndef LOGOPAL_H\n#define LOGOPAL_H\n#include <stdint.h>\n')
        f.write('static const uint32_t logo_pal[16] = {\n\t0x00000000,\n')
        for c in cen: f.write('\t0xFF%02X%02X%02X,\n' % c)
        f.write('};\n#endif\n')
if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
