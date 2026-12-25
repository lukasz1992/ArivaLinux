# exfat (built into the kernel, on by default, switch off with EXFAT=off)

- `upstream`: the source is `fs/exfat` of the kernel.org release `UPSTREAM_VER` in `sdk.conf` (7.3.10).  It is not kept here:
  `scripts/00-fetch.sh` downloads the tarball (sha256 in `scripts/checksums.sha256`), the build unpacks only this directory.
- `patches/0001-4.4-compat.patch`: everything 4.4 without MMU needs, new files included: `compat/` (buffer_head I/O instead of iomap,
  `fs_context` on `mount_bdev`, folios on pages, `clean_bdev_aliases()`), `EXFAT_SDK` #ifs.  Left out: ioctls (attributes, label, FITRIM,
  shutdown), fallocate, swap files, SEEK_HOLE/SEEK_DATA, writable shared mmap.
- `patches/0002-upcase-table-in-parts.patch`: the upper case table takes a few KiB instead of 128 KiB in one piece per mounted volume.
- `scripts/30-kernel.sh` unpacks it to `fs/exfat`, applies the patches and adds the lines in `fs/Kconfig` and `fs/Makefile` (4.4 has
  no exFAT); `configs/exfat.frag` sets `CONFIG_EXFAT_FS=y`.
- `compat/` comes from `extras/ntfs`; both are built in, so `compat.h` renames the functions of `fs_context.c`.
- Cost: 23 KB in the image (LZMA), 60 KB of RAM.  The allocation bitmap of a mounted volume stays in RAM (as upstream): 1 bit per
  cluster, 1 MB for a 1 TB disk with 128 KiB clusters.
- Update to a newer kernel.org release: change `UPSTREAM_VER` and its checksum, refresh the patches (`diff -ruN` of the unpacked
  against the adapted directory).  The version is shared with `extras/ntfs` and `extras/rtl8xxxu`.
