# NTFS=on (sdk.conf): NTFS built into the kernel like FAT.  extras/ntfs: Linux 7.3.10 fs/ntfs (downloaded) + the 4.4 compat
# patch, prepared over fs/ntfs by scripts/30-kernel.sh.  Read/write, no compression, no xattr/ACL, no named streams;
# (the driver's own warnings and messages are kept).
CONFIG_NTFS_FS=y
# CONFIG_NTFS_DEBUG is not set
# CONFIG_NTFS_FS_POSIX_ACL is not set
# CONFIG_NTFS_FS_WOF_COMPRESSION is not set
