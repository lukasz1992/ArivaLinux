# Overlay on ali_c3503d_defconfig (scripts/30-kernel.sh, merge_config.sh).
# Firmware: not built into the kernel.  scripts/pack-modules.py copies the files a shipped module names in its modinfo
# (rt2870.bin, mt7601u.bin, rtlwifi/) into the rootfs /lib/firmware, where the kernel's own file loader finds them.
# CONFIG_EXTRA_FIRMWARE is empty.
# WiFi: RT5370 (rt2800usb), module (see "Driver modules").  MT7601U is the backport in extras/mt7601u (the in-tree
# one stays off).  The in-tree rtl8xxxu of 4.4 stays off (it knows
# only RTL8723AU and RTL8188CU/8192CU): Realtek dongles (8188E/F, 8192E/F, 8710B, 8723A/B) use the backport in
# extras/rtl8xxxu (EXTRAS in sdk.conf, built by scripts/30-kernel.sh).
CONFIG_RT2800USB_RT53XX=y
# no mesh; no built-in regulatory database (world domain + beacon hints)
# (optional patch: patches/optional/mac80211-station-only-no-legacy-ciphers.patch)
# CONFIG_MAC80211_MESH is not set
# CONFIG_CFG80211_INTERNAL_REGDB is not set
# /dev/i2c-N: busybox i2cdetect/i2cget/i2cset for tuner bring-up (M3031 on SCB1) and EEPROM
CONFIG_I2C_CHARDEV=y
# /dev/kmem (writing to kernel memory through kernel pointers) is unnecessary; /dev/mem is enough for devmem
# CONFIG_DEVKMEM is not set
# AF_PACKET: networkd (DHCP and EAPOL/WPA2 client) - without it only static IP and open networks
CONFIG_PACKET=y

# DVB: core framework for the ALi S3505 frontend we are porting; dvb_net (IP-over-DVB) stays off
CONFIG_MEDIA_DIGITAL_TV_SUPPORT=y
CONFIG_DVB_CORE=y
CONFIG_DVB_ALI_M3031=y
CONFIG_DVB_ALI_S3505=y
CONFIG_ALI_VE=y
CONFIG_ALI_SGDMA=y
CONFIG_ALI_VPO=y
CONFIG_ALI_DMX=y
CONFIG_LEGACY_PTY_COUNT=4
# block: only the noop scheduler; no deadline/cfq queueing on this box
CONFIG_IOSCHED_NOOP=y
# CONFIG_IOSCHED_DEADLINE is not set
# CONFIG_IOSCHED_CFQ is not set
# CONFIG_DVB_NET is not set

# SMALL_FLASH (model: OpenWrt config/Config-kernel.in): no AIO, ELF core dumps or seccomp (-Os: the defconfig).
# KALLSYMS (~210 KB of symbol tables) is off; configs/debug.frag turns it back on for readable oopses.
# CONFIG_KALLSYMS is not set
# CONFIG_AIO is not set
# CONFIG_ELF_CORE is not set
# CONFIG_SECCOMP is not set

# No PS/2 controller in the SoC: i8042 reaches ports 0x60/0x64 via mips_io_port_base and on hardware boot hangs here
# (the log stops at "calling i8042_init"; measured on the box 2026-11-21).  KEYBOARD_ATKBD does "select SERIO_I8042",
# so the AT keyboard and PS/2 mouse must be disabled too (the set-top box has an IR remote, not PS/2).
# CONFIG_SERIO_I8042 is not set
# CONFIG_KEYBOARD_ATKBD is not set
# CONFIG_MOUSE_PS2 is not set

# Kernel modules (2026-11-22): /proc/modules, busybox insmod/rmmod.  On nommu MIPS module_alloc is the generic vmalloc_exec
# (MODULE_START is not defined), R_MIPS_26 jumps fit in a single KSEG0 segment.  No symbol versioning.
CONFIG_MODULES=y
# only the exports the shipped modules use (kernel/patches/0003, scripts/30-kernel.sh builds twice): ~110 KB less kernel
CONFIG_TRIM_UNUSED_KSYMS=y
# and drop the code and data nothing references (kernel/patches/0003, -ffunction-sections + --gc-sections for the image):
# ~400 KB less resident kernel; together with the trimming it also drops exported functions no module uses
CONFIG_LD_DEAD_CODE_DATA_ELIMINATION=y
CONFIG_MODULE_UNLOAD=y
# CONFIG_MODVERSIONS is not set
# CONFIG_MODULE_SRCVERSION_ALL is not set

# IPv6 removed entirely (decision 2026-11-22): no sit0 and ADDRCONF, smaller image; networkd and busybox use IPv4 only
# CONFIG_IPV6 is not set

# debugfs is only for bring-up: enable with EXTRA_FRAG=configs/debug.frag
# CONFIG_DEBUG_FS is not set

# Driver modules (2026-11-22): only the WiFi dongle drivers are modular.  The modules live in the initramfs and are
# loaded by their alias when the dongle shows up; the .ko files of loaded
# modules can be deleted afterwards to give the RAM back (boards/<board>/modules.list decides what is shipped and what
# is loaded).  Everything else stays built in: USB mass storage and its file system (FAT/VFAT, NLS), the ALi drivers
# (flash, GMA, IR, front panel), and (2026-11-28) the WiFi core cfg80211/mac80211, which every dongle driver needs:
# as modules their .ko files (774 KB: relocations, symbol tables) stayed in the initramfs next to the loaded code.
CONFIG_CFG80211=y
CONFIG_MAC80211=y
CONFIG_RT2X00=m
CONFIG_RT2800USB=m
CONFIG_RT2800USB_ONE_MODULE=y
# CONFIG_RTL8XXXU is not set
CONFIG_WL_MEDIATEK=y
# CONFIG_MT7601U is not set

# trim: no IPsec/LRO/diagnostics, no USB HID, no vendor tuner helpers
# CONFIG_XFRM is not set
# CONFIG_INET_LRO is not set
# CONFIG_INET_DIAG is not set
# CONFIG_INET_TCP_DIAG is not set
# CONFIG_HID is not set
# CONFIG_HID_GENERIC is not set
# CONFIG_MEDIA_SUBDRV_AUTOSELECT is not set
# CONFIG_MEDIA_TUNER is not set
# CONFIG_MEDIA_TUNER_SIMPLE is not set
# CONFIG_MEDIA_TUNER_TDA8290 is not set
# CONFIG_MEDIA_TUNER_TDA827X is not set
# CONFIG_MEDIA_TUNER_TDA18271 is not set
# CONFIG_MEDIA_TUNER_TDA9887 is not set
# CONFIG_MEDIA_TUNER_MT20XX is not set
# CONFIG_MEDIA_TUNER_XC2028 is not set
# CONFIG_MEDIA_TUNER_XC5000 is not set
# CONFIG_MEDIA_TUNER_XC4000 is not set
# CONFIG_MEDIA_TUNER_MC44S803 is not set
CONFIG_LOG_BUF_SHIFT=14

# CONFIG_MEDIA_TUNER_TEA5761 is not set
# CONFIG_MEDIA_TUNER_TEA5767 is not set
# CONFIG_MEDIA_TUNER_MT2060 is not set
# CONFIG_MEDIA_TUNER_MT2063 is not set
# CONFIG_MEDIA_TUNER_MT2266 is not set
# CONFIG_MEDIA_TUNER_MT2131 is not set
# CONFIG_MEDIA_TUNER_QT1010 is not set
# CONFIG_MEDIA_TUNER_MXL5005S is not set
# CONFIG_MEDIA_TUNER_MXL5007T is not set
# CONFIG_MEDIA_TUNER_MAX2165 is not set
# CONFIG_MEDIA_TUNER_TDA18218 is not set
# CONFIG_MEDIA_TUNER_FC0011 is not set
# CONFIG_MEDIA_TUNER_FC0012 is not set
# CONFIG_MEDIA_TUNER_FC0013 is not set
# CONFIG_MEDIA_TUNER_TDA18212 is not set
# CONFIG_MEDIA_TUNER_E4000 is not set
# CONFIG_MEDIA_TUNER_FC2580 is not set
# CONFIG_MEDIA_TUNER_M88RS6000T is not set
# CONFIG_MEDIA_TUNER_TUA9001 is not set
# CONFIG_CRYPTO_SHA256 is not set
# CONFIG_MEDIA_TUNER_SI2157 is not set
# CONFIG_MEDIA_TUNER_IT913X is not set
# CONFIG_MEDIA_TUNER_R820T is not set
# CONFIG_MEDIA_TUNER_MXL301RF is not set
# CONFIG_MEDIA_TUNER_QM1D1C0042 is not set
# CONFIG_CRYPTO_DRBG_MENU is not set
# CONFIG_CRYPTO_DRBG_HMAC is not set
# CONFIG_CRYPTO_DRBG is not set
# CONFIG_CRYPTO_SHA256 is not set
# CONFIG_INET_XFRM_MODE_TRANSPORT is not set
# CONFIG_INET_XFRM_MODE_TUNNEL is not set
# CONFIG_INET_XFRM_MODE_BEET is not set
# CONFIG_CRYPTO_RNG_DEFAULT is not set

# trim: unused kernel features (BPF and SYSCTL_EXCEPTION_TRACE are forced by NET/MIPS)
# CONFIG_COREDUMP is not set
# CONFIG_NETWORK_FILESYSTEMS is not set
# CRDA is forced back on by Kconfig (default y); keep the working defaults
# CONFIG_MAC80211_IBSS is not toggleable in 4.4 without patching 6 call sites:
# leaving it on avoids ~21 undefined symbols at link time
CONFIG_MAC80211_IBSS=y
CONFIG_MAC80211_TDLS=y

# last trim: only our frontend, no vendor tuners
# CONFIG_DVB_TUNER_DIB0070 is not set
# CONFIG_DVB_TUNER_DIB0090 is not set
# mac80211 rate control: MINSTREL_HT depends on MINSTREL; without both there is no algorithm and every WiFi driver
# fails to probe ("Failed to select rate control algorithm", error -2). Do not turn MINSTREL off.
CONFIG_MAC80211_RC_MINSTREL=y
CONFIG_MAC80211_RC_MINSTREL_HT=y
CONFIG_MAC80211_RC_DEFAULT_MINSTREL=y
# Page blocks of 512 KiB instead of 4 MiB (kernel/patches/0010, 2026-12-21): the 24 MiB zone was 6 blocks and a few unmovable
# allocations (kernel stacks, slab) cut up every one of them, so no 512 KiB block was left for a busybox mapping although
# 7-9 MB were free.  AliSimulator, tools/diag/sim/sim_linux_memtrim.py, 40 busybox processes at once (3 perturbations):
# order 10: 11-15, order 8: 20-23, order 7: 22-24, order 6: 21-24.  Costs ~16 kB of RAM (bitmap).
CONFIG_PAGEBLOCK_ORDER=7
# /proc/slabinfo and /sys/kernel/slab (2026-12-21, decision: look at fragmentation on the real box).  Only the support is
# built in: no slub_debug= on the command line, so no red zones, poisoning or tracking and no extra RAM per object.
CONFIG_SLUB_DEBUG=y
CONFIG_SLABINFO=y
# no tracing in release
# CONFIG_FTRACE is not set
# CONFIG_TRACING_EVENTS_GPIO is not set
# CONFIG_DVB_STB0899 is not set
# CONFIG_DVB_STB6100 is not set
# CONFIG_DVB_DRXK is not set
# CONFIG_DVB_TDA18271C2DD is not set
# CONFIG_DVB_SI2165 is not set
# CONFIG_DVB_CX24110 is not set
# CONFIG_DVB_CX24123 is not set
# CONFIG_DVB_MT312 is not set
# CONFIG_DVB_ZL10036 is not set
# CONFIG_DVB_ZL10039 is not set
# CONFIG_DVB_S5H1420 is not set
# CONFIG_DVB_STV0288 is not set
# CONFIG_DVB_STB6000 is not set
# CONFIG_DVB_STV0299 is not set
# CONFIG_DVB_STV6110 is not set
# CONFIG_DVB_STV0900 is not set
# CONFIG_DVB_TDA8083 is not set
# CONFIG_DVB_TDA10086 is not set
# CONFIG_DVB_TDA8261 is not set
# CONFIG_DVB_VES1X93 is not set
# CONFIG_DVB_TUNER_ITD1000 is not set
# CONFIG_DVB_TUNER_CX24113 is not set
# CONFIG_DVB_TDA826X is not set
# CONFIG_DVB_TUA6100 is not set
# CONFIG_DVB_CX24116 is not set
# CONFIG_DVB_CX24117 is not set
# CONFIG_DVB_CX24120 is not set
# CONFIG_DVB_SI21XX is not set
# CONFIG_DVB_TS2020 is not set
# CONFIG_DVB_DS3000 is not set
# CONFIG_DVB_MB86A16 is not set
# CONFIG_DVB_TDA10071 is not set
# CONFIG_DVB_SP8870 is not set
# CONFIG_DVB_SP887X is not set
# CONFIG_DVB_CX22700 is not set
# CONFIG_DVB_CX22702 is not set
# CONFIG_DVB_S5H1432 is not set
# CONFIG_DVB_DRXD is not set
# CONFIG_DVB_L64781 is not set
# CONFIG_DVB_TDA1004X is not set
# CONFIG_DVB_NXT6000 is not set
# CONFIG_DVB_MT352 is not set
# CONFIG_DVB_ZL10353 is not set
# CONFIG_DVB_DIB3000MB is not set
# CONFIG_DVB_DIB3000MC is not set
# CONFIG_DVB_DIB7000M is not set
# CONFIG_DVB_DIB7000P is not set
# CONFIG_DVB_DIB9000 is not set
# CONFIG_DVB_TDA10048 is not set
# CONFIG_DVB_AF9013 is not set
# CONFIG_DVB_EC100 is not set
# CONFIG_DVB_HD29L2 is not set
# CONFIG_DVB_STV0367 is not set
# CONFIG_DVB_CXD2820R is not set
# CONFIG_DVB_CXD2841ER is not set
# CONFIG_DVB_VES1820 is not set
# CONFIG_DVB_TDA10021 is not set
# CONFIG_DVB_TDA10023 is not set
# CONFIG_DVB_STV0297 is not set
# CONFIG_DVB_NXT200X is not set
# CONFIG_DVB_OR51211 is not set
# CONFIG_DVB_OR51132 is not set
# CONFIG_DVB_BCM3510 is not set
# CONFIG_DVB_LGDT330X is not set
# CONFIG_DVB_LGDT3305 is not set
# CONFIG_DVB_LGDT3306A is not set
# CONFIG_DVB_LG2160 is not set
# CONFIG_DVB_S5H1409 is not set
# CONFIG_DVB_AU8522 is not set
# CONFIG_DVB_AU8522_DTV is not set
# CONFIG_DVB_S5H1411 is not set
# CONFIG_DVB_S921 is not set
# CONFIG_DVB_DIB8000 is not set
# CONFIG_DVB_MB86A20S is not set
# CONFIG_DVB_TC90522 is not set
# CONFIG_DVB_PLL is not set
# CONFIG_DVB_DRX39XYJ is not set
# CONFIG_DVB_LNBH25 is not set
# CONFIG_DVB_LNBP21 is not set
# CONFIG_DVB_LNBP22 is not set
# CONFIG_DVB_ISL6405 is not set
# CONFIG_DVB_ISL6421 is not set
# CONFIG_DVB_ISL6423 is not set
# CONFIG_DVB_A8293 is not set
# CONFIG_DVB_SP2 is not set
# CONFIG_DVB_LGS8GL5 is not set
# CONFIG_DVB_LGS8GXX is not set
# CONFIG_DVB_ATBM8830 is not set
# CONFIG_DVB_IX2505V is not set
# CONFIG_DVB_M88RS2000 is not set
# CONFIG_DVB_AF9033 is not set
# CONFIG_DVB_HORUS3A is not set
# CONFIG_DVB_ASCOT2E is not set

# High-block zone for large no-MMU userspace mappings (MEMORY_MAP.txt v2, 4.2)
# root: the squashfs "rootfs" = mtd8, the first partition ali-sflash adds after the 8 of the board table
# (docs/rootfs-layout.md); no initramfs.  A missing/bad squashfs = "VFS: Unable to mount root fs" panic -> reboot
# loop (panic=3): recovery over the UART (loader).
CONFIG_CMDLINE="console=ttyS0,115200e8 loglevel=5 nowait kernelcore=24M oops=panic panic=3 root=/dev/mtdblock8 rootfstype=squashfs ro init=/sbin/initd"
# CONFIG_BLK_DEV_INITRD is not set

# Root file systems (docs/rootfs-layout.md, 2026-12-20): squashfs (zlib) after the maincode chunk, read through the
# read-only mtdblock (no 64 KiB write cache); jffs2 "rootfs_data" (mounted as mtd:rootfs_data) as the overlay upper.
# zlib only: xz is not used anywhere (the kernel image is unpacked by the loader, the initramfs is uncompressed).
CONFIG_MISC_FILESYSTEMS=y
CONFIG_SQUASHFS=y
CONFIG_SQUASHFS_FILE_DIRECT=y
CONFIG_SQUASHFS_DECOMP_SINGLE=y
CONFIG_SQUASHFS_ZLIB=y
# CONFIG_SQUASHFS_XZ is not set
# CONFIG_SQUASHFS_LZO is not set
# CONFIG_SQUASHFS_LZ4 is not set
# CONFIG_SQUASHFS_XATTR is not set
# CONFIG_MTD_BLOCK is not set
CONFIG_MTD_BLOCK_RO=y
CONFIG_JFFS2_FS=y
CONFIG_JFFS2_FS_DEBUG=0
# CONFIG_JFFS2_FS_WRITEBUFFER is not set
# CONFIG_JFFS2_SUMMARY is not set
CONFIG_JFFS2_FS_XATTR=y
# CONFIG_JFFS2_FS_POSIX_ACL is not set
# CONFIG_JFFS2_FS_SECURITY is not set
CONFIG_JFFS2_COMPRESSION_OPTIONS=y
CONFIG_JFFS2_ZLIB=y
# CONFIG_JFFS2_LZO is not set
CONFIG_JFFS2_RTIME=y
# CONFIG_JFFS2_RUBIN is not set
CONFIG_JFFS2_CMODE_PRIORITY=y
CONFIG_OVERLAY_FS=y
# CONFIG_XZ_DEC is not set

# OSD 1920x1080 CLUT8 with two pages (page flip) for the application; the framebuffer region is the same size
CONFIG_ALI_OSD_1080=y
# CONFIG_ALI_OSD_720 is not set
