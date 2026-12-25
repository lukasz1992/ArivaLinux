# EXFAT=on (sdk.conf): exFAT built into the kernel like FAT.  extras/exfat: Linux 7.3.10 fs/exfat (downloaded) + the 4.4 compat
# patches, put into fs/exfat by scripts/30-kernel.sh.  Read/write; no ioctls, no fallocate.
CONFIG_EXFAT_FS=y
CONFIG_EXFAT_DEFAULT_IOCHARSET="utf8"
