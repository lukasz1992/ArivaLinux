#!/usr/bin/env python3
"""Synthetic inputs for test_host.c: maincode chunks with a squashfs after them (mksquashfs -comp gzip -b 65536).

  python3 -I gen_fixture.py OUTDIR
  old.abs      chunk + squashfs A (about 300 KB)             -> the flash content before the update
  new.abs      chunk (other stream) + squashfs B (about 420 KB, longer than A)
  short.abs    chunk (other stream) + squashfs C (about 120 KB, shorter than A)
  nosq.abs     chunk only (old images: no rootfs)
  trunc.abs    chunk + squashfs cut in the middle (bytes_used past the file end): refused
  cross.abs    chunk with span 0x60000 (maincode_end 0x60000): its squashfs crosses it: refused
  image.bin    whole flash layout: NCRC chunk at 0, maincode chunk at 0x130000 + squashfs, file ends at 0x590000
"""
import os
import random
import struct
import subprocess
import sys
import tempfile

MAIN_ID = 0x01FE0101
MAIN_OFF = 0x130000
PART = 0x460000             # maincode partition = 0x130000..0x590000 (box)
SPAN_BOX = 0x46C200         # maincode span of the box: next chunk at 0x59C200


def crc_mpeg2(data):
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) & 0xFFFFFFFF if crc & 0x80000000 else (crc << 1) & 0xFFFFFFFF
    return crc


def chunk(stream, span, seed=None, ncrc=False):
    length = 112 + len(stream)
    h = bytearray(128)
    struct.pack_into(">IIII", h, 0, MAIN_ID, length, span, 0)
    h[16:24] = b"maincode"
    body = bytes(h[16:]) + stream
    if ncrc:
        struct.pack_into(">I", h, 12, 0x4E435243)
    else:
        struct.pack_into(">I", h, 12, crc_mpeg2(body[:length]))
    return bytes(h) + stream


def squashfs(outdir, tag, nbytes, seed):
    rnd = random.Random(seed)
    src = tempfile.mkdtemp(prefix="sq-src-", dir=outdir)
    with open(os.path.join(src, "data.bin"), "wb") as f:
        f.write(bytes(rnd.getrandbits(8) for _ in range(nbytes)))
    out = os.path.join(outdir, tag + ".sqsh")
    subprocess.run(["mksquashfs", src, out, "-comp", "gzip", "-b", "65536", "-noappend", "-all-root",
                    "-no-progress"], check=True, stdout=subprocess.DEVNULL)
    with open(out, "rb") as f:
        data = f.read()
    os.remove(out)
    subprocess.run(["rm", "-rf", src], check=True)
    assert data[:4] == b"hsqs"
    return data


def stream(seed, n):
    return random.Random(seed).randbytes(n)


def pad_to(b, n):
    return b + b"\xff" * (n - len(b))


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    sa = squashfs(out, "sqA", 280000, 1)
    sb = squashfs(out, "sqB", 400000, 2)
    sc = squashfs(out, "sqC", 110000, 3)
    ch_old = chunk(stream(10, 200000), SPAN_BOX)
    ch_new = chunk(stream(11, 200000), SPAN_BOX)
    ch_short = chunk(stream(12, 200000), SPAN_BOX)

    def write(name, data):
        with open(os.path.join(out, name), "wb") as f:
            f.write(data)

    write("old.abs", pad_to(ch_old, 0x40000) + sa)
    write("new.abs", pad_to(ch_new, 0x40000) + sb)
    write("short.abs", pad_to(ch_short, 0x40000) + sc)
    write("nosq.abs", pad_to(ch_new, 0x40000))
    write("trunc.abs", pad_to(ch_new, 0x40000) + sb[:200000])
    write("cross.abs", pad_to(chunk(stream(13, 200000), 0x60000), 0x40000) + sa)
    # whole flash layout: NCRC chunk at 0 (span to the maincode), maincode at 0x130000 with its squashfs
    dummy = chunk(b"\0" * 0x100, MAIN_OFF, ncrc=True)
    tail = chunk(b"\0" * 0x100, 0, ncrc=True)             # the chunk after maincode (osd_string): the chain ends there
    img = bytearray(b"\xff" * 0x5A0000)                  # the flash ends at 0x5A0000 in this test
    img[SPAN_BOX + MAIN_OFF:SPAN_BOX + MAIN_OFF + len(tail)] = tail
    img[0:len(dummy)] = dummy
    img[MAIN_OFF:MAIN_OFF + len(ch_old)] = ch_old
    img[MAIN_OFF + 0x40000:MAIN_OFF + 0x40000 + len(sa)] = sa
    write("image.bin", bytes(img))


if __name__ == "__main__":
    main()
