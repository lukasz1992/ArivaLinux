#!/usr/bin/env python3
# mkbigaud.py IN.mp4 OUT.mp4: the same movie with the second sample of its sound track declared 70000 bytes long (more
# than an audio frame can be, and more than a 16-bit PES length can hold).  The sample is alone in its chunk (IN is an
# AC-3 movie made by run.sh: one sample in each of the first chunks), so the bytes after it are not moved, and the
# first sample is removed by the edit list.  The source must skip that sample, not put a wrong PES length on it.
import struct
import sys

CONT = {b'moov', b'trak', b'mdia', b'minf', b'stbl'}


def children(d, off, end):
    while off + 8 <= end:
        size, typ = struct.unpack('>I4s', d[off:off + 8])
        hl = 8
        if size == 1:
            size, hl = struct.unpack('>Q', d[off + 8:off + 16])[0], 16
        elif size == 0:
            size = end - off
        yield off, size, hl, typ
        off += size


def find_sound_stsz(d, off, end):
    for o, size, hl, typ in children(d, off, end):
        if typ == b'trak':
            info = {}
            scan(d, o + hl, o + size, info)
            if info.get('soun') and 'stsz' in info:
                return info['stsz']
        elif typ in CONT:
            r = find_sound_stsz(d, o + hl, o + size)
            if r is not None:
                return r
    return None


def scan(d, off, end, info):
    for o, size, hl, typ in children(d, off, end):
        if typ in (b'mdia', b'minf', b'stbl'):
            scan(d, o + hl, o + size, info)
        elif typ == b'hdlr':
            info['soun'] = d[o + 16:o + 20] == b'soun'
        elif typ == b'stsz':
            # full box: version / flags, sample_size (0: a table), sample_count, then the table
            size_fixed = struct.unpack('>I', d[o + 12:o + 16])[0]
            count = struct.unpack('>I', d[o + 16:o + 20])[0]
            if size_fixed == 0:
                info['stsz'] = (o + 20, count)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    d = bytearray(open(src, 'rb').read())
    tbl = find_sound_stsz(d, 0, len(d))
    if tbl is None:
        sys.exit('no sound track with a size table')
    entry, count = tbl
    if count < 2:
        sys.exit('the sound track is too short')
    struct.pack_into('>I', d, entry + 4, 70000)		# sample 1
    open(dst, 'wb').write(bytes(d))
    print(dst)


if __name__ == '__main__':
    main()
