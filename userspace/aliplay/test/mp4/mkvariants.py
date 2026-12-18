#!/usr/bin/env python3
# mkvariants.py IN.mp4 OUTPREFIX: writes the same movie with the other table forms the source reads, for the byte
# comparison in run.sh (the remux must not change):
#   OUTPREFIX_co64.mp4  stco -> co64 (64-bit chunk offsets)
#   OUTPREFIX_stz2.mp4  stsz -> stz2 (16-bit sample sizes; only when every size fits)
#   OUTPREFIX_v1.mp4    mvhd, mdhd, elst -> version 1 (64-bit durations and media times)
#   OUTPREFIX_nostss.mp4  the sync table (stss) dropped: every sample is a sync sample
#   OUTPREFIX_enc.mp4   the audio sample entry renamed enca (an encrypted track: must be refused)
# Only for a file whose moov comes after mdat (the chunk offsets do not move: the moov is rewritten, the mdat is not).
import struct
import sys

CONT = {b'moov', b'trak', b'mdia', b'minf', b'stbl', b'edts'}


def boxes(d, off, end):
    while off < end:
        size, typ = struct.unpack('>I4s', d[off:off + 8])
        hl = 8
        if size == 1:
            size = struct.unpack('>Q', d[off + 8:off + 16])[0]
            hl = 16
        elif size == 0:
            size = end - off
        yield off, size, hl, typ
        off += size


def conv(d, off, end, mode):
    out = bytearray()
    for o, size, hl, typ in boxes(d, off, end):
        body = d[o + hl:o + size]
        newtyp = typ
        if typ in CONT:
            body = conv(d, o + hl, o + size, mode)
        elif mode == 'co64' and typ == b'stco':
            n = struct.unpack('>I', body[4:8])[0]
            vals = struct.unpack('>%dI' % n, body[8:8 + 4 * n])
            body = body[:4] + struct.pack('>I', n) + struct.pack('>%dQ' % n, *vals)
            newtyp = b'co64'
        elif mode == 'stz2' and typ == b'stsz':
            fixed, n = struct.unpack('>II', body[4:12])
            if fixed == 0:
                sizes = struct.unpack('>%dI' % n, body[12:12 + 4 * n])
                if max(sizes) < 65536:
                    body = bytes(4) + bytes([0, 0, 0, 16]) + struct.pack('>I', n) + \
                        struct.pack('>%dH' % n, *sizes)
                    newtyp = b'stz2'
        elif mode == 'nostss' and typ == b'stss':
            continue  # no sync table: every sample is a sync sample
        elif mode == 'enc' and typ == b'stsd' and b'mp4a' in body:
            body = body.replace(b'mp4a', b'enca')
        elif mode == 'v1' and typ in (b'mvhd', b'mdhd') and body[0] == 0:
            creation, modif, ts, dur = struct.unpack('>IIII', body[4:20])
            body = bytes([1, 0, 0, 0]) + struct.pack('>QQIQ', creation, modif, ts, dur) + body[20:]
        elif mode == 'v1' and typ == b'elst' and body[0] == 0:
            n = struct.unpack('>I', body[4:8])[0]
            ents = []
            for i in range(n):
                seg, media, rate = struct.unpack('>IiI', body[8 + 12 * i:20 + 12 * i])
                ents.append(struct.pack('>QqI', seg, media, rate))
            body = bytes([1, 0, 0, 0]) + struct.pack('>I', n) + b''.join(ents)
        out += struct.pack('>I4s', 8 + len(body), newtyp) + body
    return bytes(out)


def main():
    src, prefix = sys.argv[1], sys.argv[2]
    d = open(src, 'rb').read()
    for mode, suffix in (('co64', 'co64'), ('stz2', 'stz2'), ('v1', 'v1'), ('nostss', 'nostss'), ('enc', 'enc')):
        out = bytearray()
        for o, size, hl, typ in boxes(d, 0, len(d)):
            if typ == b'moov':
                body = conv(d, o + hl, o + size, mode)
                out += struct.pack('>I4s', 8 + len(body), b'moov') + body
            else:
                out += d[o:o + size]
        open('%s_%s.mp4' % (prefix, suffix), 'wb').write(bytes(out))
        print('%s_%s.mp4' % (prefix, suffix))


if __name__ == '__main__':
    main()
