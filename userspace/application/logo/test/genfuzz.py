# genfuzz.py: mutated inputs for fuzzdrv (scratch; python3 -I).  Seeds: real captures and the carousel module.
# genfuzz.py: mutated inputs for fuzzdrv (test side).  Usage: python3 -I genfuzz.py LOGOS_DIR TS_FILE OUT_DIR
#   LOGOS_DIR: the capture study output (png/, carousel/module2_v65.bin, carousel/pds.tgz)
import sys, os, random, glob, gzip, io, tarfile
H = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, H)
import lgref, ref
R = random.Random(12345)
LOGOS, TSF, OUT = sys.argv[1], sys.argv[2], sys.argv[3]
def mutate(b):
    b = bytearray(b)
    for _ in range(R.randint(1, 4)):
        k = R.randrange(9)
        if not b: break
        i = R.randrange(len(b))
        if k == 0: b[i] ^= 1 << R.randrange(8)
        elif k == 1: b[i] = R.randrange(256)
        elif k == 2: b = b[:i]                                   # truncate
        elif k == 3: b[i:i] = bytes(R.randrange(256) for _ in range(R.randint(1, 8)))
        elif k == 4: del b[i:i + R.randint(1, 16)]
        elif k == 5 and i + 2 <= len(b): b[i:i + 2] = bytes([0xFF, R.choice([0xFF, 0x00, 0x7F])])
        elif k == 6: b[i:i + 16] = bytes(16)
        elif k == 7 and i + 4 <= len(b): b[i:i + 4] = (R.randrange(1 << 32)).to_bytes(4, 'big')
        else: b[i] = (b[i] + 1) & 255
    return bytes(b)
def write(d, name, data):
    os.makedirs(d, exist_ok=True)
    open(os.path.join(d, name), 'wb').write(data)
pngs = sorted(glob.glob(os.path.join(LOGOS, 'png', '*.png')))
pal = lgref.parse_palette(os.path.join(H, '..', 'logopal.h'))
for k in range(480):
    write(OUT + '/png', 'p%04d.bin' % k, mutate(open(R.choice(pngs), 'rb').read()))
lgs = []
for f in pngs[:60]:
    w, h, rows = lgref.png_pixels(open(f, 'rb').read())
    c160 = lgref.scale(rows, pal); c80 = lgref.scale80(rows, pal)
    lgref.prepare(c160, 160, 120, 3, 3, pal); lgref.prepare(c80, 80, 60, 2, 2, pal)
    lgs.append(lgref.build_file(c160, c80, True))
for k in range(480):
    write(OUT + '/lg', 'l%04d.bin' % k, mutate(R.choice(lgs)))
mod = open(os.path.join(LOGOS, 'carousel', 'module2_v65.bin'), 'rb').read()
for k in range(300):
    write(OUT + '/mod', 'm%04d.bin' % k, mutate(mod))
tgz = open(os.path.join(LOGOS, 'carousel', 'pds.tgz'), 'rb').read()
for k in range(200):
    write(OUT + '/gz', 'g%04d.bin' % k, mutate(tgz))
# tar with mutated database pages, recompressed: reaches the page parser itself
tar = gzip.decompress(tgz)
tf = tarfile.open(fileobj=io.BytesIO(tar))
mem = tf.getmember('channels.sqlite'); dbb = tf.extractfile(mem).read()
for k in range(100):
    b = bytearray(dbb)
    for _ in range(R.randint(1, 6)):
        pg = R.randrange(len(b) // 4096) * 4096
        off = pg + R.randrange(4096)
        b[off] = R.randrange(256)
        if R.random() < 0.3: b[pg + 100 + R.randrange(3)] = R.choice([0x0d, 0x05, 0x0a, 0x02, 0x00])
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode='w') as w:
        for m in tf.getmembers():
            data = bytes(b) if m.name == 'channels.sqlite' else (tf.extractfile(m).read() if m.isfile() else b'')
            ti = tarfile.TarInfo(m.name); ti.size = len(data); w.addfile(ti, io.BytesIO(data))
    write(OUT + '/gz', 's%04d.bin' % k, gzip.compress(buf.getvalue()))
ts = open(TSF, 'rb').read()
n = len(ts) // 188
for k in range(500):
    start = R.randrange(n - 400) * 188
    cnt = R.randint(20, 300)
    data = bytearray(ts[start:start + cnt * 188])
    # some windows around the carousel PID, others pictures
    if R.random() < 0.5:
        data = bytearray(b''.join(ts[i*188:(i+1)*188] for i in range(n) if (ts[i*188+1] & 0x1F) == 0x10 and ((ts[i*188+1] & 0x1F) << 8 | ts[i*188+2]) == 4160)[:cnt*188])
    if R.random() < 0.7: data = bytearray(mutate(bytes(data)))
    write(OUT + '/ts', 't%04d.bin' % k, bytes(data))
print('generated')
