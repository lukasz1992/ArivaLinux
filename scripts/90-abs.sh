#!/bin/bash
# 90: packing: vmlinux.bin -> maincode.abs = the maincode chunk (128-byte header + LZMA stream), then 0xFF up to the next
# 0x10000 boundary, then the root file system as squashfs (zlib, 64 KiB blocks), padded with 0xFF to 0x10000
# (docs/rootfs-layout.md).  The chunk header (LENGTH, CRC) covers only the stream, so the loader never sees the squashfs;
# the kernel finds it after the stream ("rootfs") and the rest of the region becomes the jffs2 "rootfs_data".
# The header layout (span, name, version, time) comes from boards/<board>/board.conf; no flash dump is needed.
# NO_SQUASHFS=1: the chunk alone (the kernel then stays on its rescue initramfs).
. "$(dirname "$0")/lib.sh"; need python3
K="$OUT_DIR/kernel/vmlinux.bin"; [ -f "$K" ] || die "missing $K - run 30-kernel.sh"
python3 -I "$SDK_ROOT/tools/mkabs.py" --board-conf "$BOARD_DIR/board.conf" --kernel "$K" \
    --chunk-out "$OUT_DIR/maincode.abs" --skip-entry-check
if [ -z "${NO_SQUASHFS:-}" ]; then
    need mksquashfs
    [ -d "$OUT_DIR/rootfs" ] || die "missing $OUT_DIR/rootfs - run 20-userspace.sh"
    S="$OUT_DIR/rootfs.sqfs"; rm -f "$S"
    mksquashfs "$OUT_DIR/rootfs" "$S" -comp gzip -Xcompression-level 9 -b 65536 -noappend -all-root -no-xattrs \
        -no-progress >/dev/null || die "mksquashfs failed"
    # chunk -> pad -> squashfs -> pad; checks: the squashfs must leave >= 5 erase blocks for jffs2 before the end of the
    # region ((0x130000 + span) rounded down to 0x10000: that erase block holds the next chunk's header)
    python3 -I - "$OUT_DIR/maincode.abs" "$S" "$MAINCODE_SPAN" <<'EOF' || die "squashfs does not fit"
import struct, sys
abs_path, sq_path, span = sys.argv[1], sys.argv[2], int(sys.argv[3], 0)
BLK, BASE = 0x10000, 0x130000
chunk = open(abs_path, "rb").read()
sq = open(sq_path, "rb").read()
length = struct.unpack_from(">I", chunk, 4)[0]
assert len(chunk) == 16 + length, "chunk-out has unexpected padding"
off = -(-len(chunk) // BLK) * BLK
sq_len = -(-len(sq) // BLK) * BLK
region = ((BASE + span) // BLK) * BLK - BASE
data = region - (off + sq_len)
print(f"[sdk] maincode: stream {len(chunk):#x}, squashfs at +{off:#x} ({len(sq)} B, {sq_len // BLK} blocks), "
      f"rootfs_data {data // BLK} blocks ({data // 1024} KiB)")
if data < 5 * BLK:
    sys.exit(f"rootfs_data would have {data // BLK} erase blocks (< 5)")
out = chunk + b"\xff" * (off - len(chunk)) + sq + b"\xff" * (sq_len - len(sq))
open(abs_path, "wb").write(out)
EOF
fi
( cd "$OUT_DIR" && sha256sum maincode.abs > SHA256SUMS )
log "done: $OUT_DIR/maincode.abs"
