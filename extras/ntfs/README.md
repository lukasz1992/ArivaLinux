# ntfs (built into the kernel, on by default, switch off with NTFS=off)

- `upstream`: the source is `fs/ntfs` (ntfsplus) of the kernel.org release `UPSTREAM_VER` in `sdk.conf` (7.3.10).  It is not
  kept here: `scripts/00-fetch.sh` downloads the tarball (sum in `scripts/checksums.sha256`), the build unpacks that directory.
- `patches/0001-4.4-compat.patch`: everything 4.4 without MMU needs, new files included: `compat/` (folios on pages,
  buffer_head I/O instead of iomap, `fs_context` on `mount_bdev`), `stream.h` stub, a reduced Makefile (no compression,
  xattr/ACL, named streams, sysctl, fiemap, fallocate, ioctls, NFS export), `NTFS_SDK` #ifs.
- `patches/0002-drop-bitmap-cache-after-free-count.patch`: the bitmap pages read to count the free space are dropped.
- `scripts/30-kernel.sh` replaces `fs/ntfs` with it and applies the patches (`upstream_src` in `scripts/lib.sh`); `configs/ntfs.frag` sets `CONFIG_NTFS_FS=y`.
- The driver never replays `$LogFile` and a read-write mount empties it.  `diskd` keeps a volume with an unfinished journal
  read-only unless `force` is given (`userspace/diskd/README.md`); `mount(8)` does not check.
- Update to a newer kernel.org release: set `UPSTREAM_VER` and its sum, refresh the patches (`diff -ruN` of the
  upstream directory against the adapted tree); `extras/rtl8xxxu` uses the same release.
