# busybox: nommu, static PIE (the -static-pie flag is added by the SDK wrapper: scripts/lib.sh make_cc)
CONFIG_STATIC=n
CONFIG_PIE=n
CONFIG_NOMMU=y
CONFIG_CROSS_COMPILER_PREFIX=""
# MTD: flash is written by aliupdate (userspace/aliupdate), no busybox flash tools
# CONFIG_FLASH_ERASEALL is not set
# CONFIG_FLASHCP is not set
# CONFIG_FLASH_LOCK is not set
# CONFIG_FLASH_UNLOCK is not set
CONFIG_DD=y
CONFIG_CMP=y
# applet pruning (2026-11-19): dpkg/rpm, mail, printing, UBI/NAND, swap, VT console, runit (init is enough), vi
# CONFIG_DPKG is not set
# CONFIG_DPKG_DEB is not set
# CONFIG_RPM is not set
# CONFIG_RPM2CPIO is not set
# CONFIG_MAKEMIME is not set
# CONFIG_POPMAILDIR is not set
# CONFIG_REFORMIME is not set
# CONFIG_SENDMAIL is not set
# CONFIG_LPD is not set
# CONFIG_LPR is not set
# CONFIG_LPQ is not set
# CONFIG_UBIATTACH is not set
# CONFIG_UBIDETACH is not set
# CONFIG_UBIMKVOL is not set
# CONFIG_UBIRMVOL is not set
# CONFIG_UBIRSVOL is not set
# CONFIG_UBIUPDATEVOL is not set
# CONFIG_UBIRENAME is not set
# CONFIG_NANDWRITE is not set
# CONFIG_NANDDUMP is not set
# CONFIG_MKSWAP is not set
# CONFIG_SWAPON is not set
# CONFIG_SWAPOFF is not set
# CONFIG_CHVT is not set
# CONFIG_DEALLOCVT is not set
# CONFIG_DUMPKMAP is not set
# CONFIG_FGCONSOLE is not set
# CONFIG_KBD_MODE is not set
# CONFIG_LOADFONT is not set
# CONFIG_LOADKMAP is not set
# CONFIG_OPENVT is not set
# CONFIG_SETCONSOLE is not set
# CONFIG_SETFONT is not set
# CONFIG_SETKEYCODES is not set
# CONFIG_SETLOGCONS is not set
# CONFIG_SHOWKEY is not set
# CONFIG_CONSPY is not set
# CONFIG_CHPST is not set
# CONFIG_ENVDIR is not set
# CONFIG_ENVUIDGID is not set
# CONFIG_RUNSV is not set
# CONFIG_RUNSVDIR is not set
# CONFIG_SETUIDGID is not set
# CONFIG_SOFTLIMIT is not set
# CONFIG_SV is not set
# CONFIG_SVC is not set
# CONFIG_SVLOGD is not set
# CONFIG_SVOK is not set
# CONFIG_VI is not set
# SMALL_FLASH (model: OpenWrt Config-defaults.in, 2026-11-19): tools, network servers, archivers other than gzip/tar
# CONFIG_BC is not set
# CONFIG_BOOTCHARTD is not set
# CONFIG_POWERTOP is not set
# CONFIG_READPROFILE is not set
# CONFIG_SETARCH is not set
# CONFIG_LINUX32 is not set
# CONFIG_LINUX64 is not set
# CONFIG_RDEV is not set
# CONFIG_FREERAMDISK is not set
# CONFIG_RAIDAUTORUN is not set
# CONFIG_MAKEDEVS is not set
# CONFIG_MAN is not set
# CONFIG_ED is not set
# CONFIG_HEXEDIT is not set
# CONFIG_FSCK_MINIX is not set
# CONFIG_MKFS_MINIX is not set
# CONFIG_MKE2FS is not set
# CONFIG_MKFS_EXT2 is not set
# CONFIG_CAL is not set
# CONFIG_FTPD is not set
# CONFIG_TFTPD is not set
# CONFIG_DNSD is not set
# CONFIG_UDHCPD is not set
# CONFIG_DHCPRELAY is not set
# CONFIG_DUMPLEASES is not set
# CONFIG_FAKEIDENTD is not set
# CONFIG_INETD is not set
# CONFIG_NBDCLIENT is not set
# CONFIG_PSCAN is not set
# CONFIG_SLATTACH is not set
# CONFIG_SSL_SERVER is not set
# CONFIG_WHOIS is not set
# CONFIG_ZCIP is not set
# CONFIG_LZOP is not set
# CONFIG_LZMA is not set
# CONFIG_UNLZMA is not set
# CONFIG_LZCAT is not set
# CONFIG_XZ is not set
# CONFIG_UNXZ is not set
# CONFIG_XZCAT is not set
# CONFIG_BZIP2 is not set
# CONFIG_BUNZIP2 is not set
# CONFIG_BZCAT is not set
# CONFIG_CPIO is not set
# CONFIG_UNZIP is not set
# rarely needed + httpd + sha3sum (2026-11-19)
# CONFIG_FDFORMAT is not set
# CONFIG_FDFLUSH is not set
# CONFIG_MT is not set
# CONFIG_RX is not set
# CONFIG_BEEP is not set
# CONFIG_ASCII is not set
# CONFIG_MIM is not set
# CONFIG_SCRIPT is not set
# CONFIG_SCRIPTREPLAY is not set
# CONFIG_TS is not set
# CONFIG_RESUME is not set
# CONFIG_BLKDISCARD is not set
# CONFIG_FSTRIM is not set
# CONFIG_FSFREEZE is not set
# CONFIG_HDPARM is not set
# CONFIG_IFENSLAVE is not set
# CONFIG_ETHER_WAKE is not set
# CONFIG_IPTUNNEL is not set
# CONFIG_TUNCTL is not set
# CONFIG_HTTPD is not set
# CONFIG_SHA3SUM is not set
# base (2026-11-19): ~134 applets remain (the list in docs/roadmap.md is not needed - check busybox.links)
# CONFIG_ACPID is not set
# CONFIG_ADD_SHELL is not set
# CONFIG_ADJTIMEX is not set
# CONFIG_ARP is not set
# CONFIG_ARPING is not set
# CONFIG_BASE32 is not set
# CONFIG_BASE64 is not set
# CONFIG_BLOCKDEV is not set
# CONFIG_BRCTL is not set
# CONFIG_CHAT is not set
# CONFIG_CHATTR is not set
# CONFIG_CHGRP is not set
# CONFIG_CHPASSWD is not set
# CONFIG_CHROOT is not set
# CONFIG_CHRT is not set
# CONFIG_CKSUM is not set
# CONFIG_COMM is not set
# CONFIG_CRC32 is not set
# CONFIG_CROND is not set
# CONFIG_CRONTAB is not set
# CONFIG_CRYPTPW is not set
# CONFIG_CTTYHACK is not set
# CONFIG_DIFF is not set
# CONFIG_DNSDOMAINNAME is not set
# CONFIG_DOS2UNIX is not set
# CONFIG_EGREP is not set
# CONFIG_EJECT is not set
# CONFIG_EXPAND is not set
# CONFIG_FACTOR is not set
# CONFIG_FALLOCATE is not set
# CONFIG_FATATTR is not set
# CONFIG_FBSPLASH is not set
# CONFIG_FGREP is not set
# CONFIG_FINDFS is not set
# CONFIG_FLOCK is not set
# CONFIG_FOLD is not set
# CONFIG_FSYNC is not set
# CONFIG_FTPGET is not set
# CONFIG_FTPPUT is not set
# CONFIG_FUSER is not set
# CONFIG_GETFATTR is not set
# CONFIG_GETOPT is not set
# CONFIG_GROUPS is not set
# CONFIG_HD is not set
# CONFIG_HOSTID is not set
# CONFIG_HUSH is not set
# CONFIG_IFDOWN is not set
# CONFIG_IFPLUGD is not set
# CONFIG_IFUP is not set
# CONFIG_INSTALL is not set
# CONFIG_IONICE is not set
# CONFIG_IOSTAT is not set
# CONFIG_IPADDR is not set
# CONFIG_IPCALC is not set
# CONFIG_IPCRM is not set
# CONFIG_IPCS is not set
# CONFIG_IPLINK is not set
# CONFIG_IPNEIGH is not set
# CONFIG_IPROUTE is not set
# CONFIG_IPRULE is not set
# CONFIG_KILLALL5 is not set
# CONFIG_LAST is not set
# CONFIG_LINK is not set
# CONFIG_LINUXRC is not set
# CONFIG_LOGNAME is not set
# CONFIG_LOSETUP is not set
# CONFIG_LSATTR is not set
# CONFIG_LSBLK is not set
# CONFIG_LSOF is not set
# CONFIG_LSPCI is not set
# CONFIG_LSSCSI is not set
# CONFIG_MESG is not set
# CONFIG_MKDOSFS is not set
# CONFIG_MKFIFO is not set
# CONFIG_MKPASSWD is not set
# CONFIG_MORE is not set
# CONFIG_MOUNTPOINT is not set
# CONFIG_MPSTAT is not set
# CONFIG_NAMEIF is not set
# CONFIG_NL is not set
# CONFIG_NMETER is not set
# CONFIG_NOHUP is not set
# CONFIG_NOLOGIN is not set
# CONFIG_NPROC is not set
# CONFIG_NSENTER is not set
# CONFIG_OD is not set
# CONFIG_PARTPROBE is not set
# CONFIG_PASTE is not set
# CONFIG_PATCH is not set
# CONFIG_PGREP is not set
# CONFIG_PING6 is not set
# CONFIG_PIPE_PROGRESS is not set
# CONFIG_PIVOT_ROOT is not set
# CONFIG_PKILL is not set
# CONFIG_PMAP is not set
# CONFIG_PRINTENV is not set
# CONFIG_PSTREE is not set
# CONFIG_PWDX is not set
# CONFIG_RDATE is not set
# CONFIG_READAHEAD is not set
# CONFIG_REALPATH is not set
# CONFIG_REMOVE_SHELL is not set
# CONFIG_RENICE is not set
# CONFIG_RESIZE is not set
# CONFIG_REV is not set
# CONFIG_RTCWAKE is not set
# CONFIG_RUN_INIT is not set
# CONFIG_RUN_PARTS is not set
# CONFIG_RUNLEVEL is not set
# CONFIG_SEEDRNG is not set
# CONFIG_SETFATTR is not set
# CONFIG_SETPRIV is not set
# CONFIG_SETSERIAL is not set
# CONFIG_SETSID is not set
# CONFIG_SHA1SUM is not set
# CONFIG_SHA384SUM is not set
# CONFIG_SHA512SUM is not set
# CONFIG_SHRED is not set
# CONFIG_SHUF is not set
# CONFIG_SMEMCAP is not set
# CONFIG_SPLIT is not set
# CONFIG_SSL_CLIENT is not set
# CONFIG_START_STOP_DAEMON is not set
# CONFIG_SULOGIN is not set
# CONFIG_SUM is not set
# CONFIG_SWITCH_ROOT is not set
# CONFIG_TAC is not set
# CONFIG_TASKSET is not set
# CONFIG_TC is not set
# CONFIG_TCPSVD is not set
# CONFIG_TFTP is not set
# CONFIG_TRACEROUTE is not set
# CONFIG_TRACEROUTE6 is not set
# CONFIG_TREE is not set
# CONFIG_TRUNCATE is not set
# CONFIG_TSORT is not set
# CONFIG_TTY is not set
# CONFIG_TTYSIZE is not set
# CONFIG_UDHCPC6 is not set
# CONFIG_UDPSVD is not set
# CONFIG_UEVENT is not set
# CONFIG_UNEXPAND is not set
# CONFIG_UNIX2DOS is not set
# CONFIG_UNLINK is not set
# CONFIG_USERS is not set
# CONFIG_UUDECODE is not set
# CONFIG_UUENCODE is not set
# CONFIG_UUIDGEN is not set
# CONFIG_VCONFIG is not set
# CONFIG_VLOCK is not set
# CONFIG_VMSTAT is not set
# CONFIG_VOLNAME is not set
# CONFIG_W is not set
# CONFIG_WALL is not set
# CONFIG_WATCH is not set
# CONFIG_WHO is not set
# CONFIG_XXD is not set
# CONFIG_YES is not set
# CONFIG_BB_ARCH is not set
# CONFIG_BB_SYSCTL is not set
# ifconfig/route instead of ip (2026-12-03, smaller; ip off at the end of the file), no tunnels; no klogd (dmesg) and dc (2026-11-19)
# CONFIG_FEATURE_IP_TUNNEL is not set
# CONFIG_KLOGD is not set
# CONFIG_DC is not set
# fsck: only the wrapper for fsck.<type> that we do not have
# CONFIG_FSCK is not set
# LTO (2026-11-19): -1.5% size; archives via gcc-ar (scripts/20-userspace.sh). MIPS16 dropped: GCC 16.2 ICE
CONFIG_EXTRA_CFLAGS="-flto=auto"
CONFIG_EXTRA_LDFLAGS="-flto=auto"
# nommu: NOFORK applets inside the shell (4.5x faster), the shell finds applets itself without symlinks (2026-11-19)
CONFIG_FEATURE_PREFER_APPLETS=y
CONFIG_FEATURE_SH_STANDALONE=y
CONFIG_FEATURE_SH_NOFORK=y
# kernel modules (the kernel now has CONFIG_MODULES: /proc/modules): lsmod reads /proc/modules, insmod/rmmod via init_module/delete_module
CONFIG_INSMOD=y
CONFIG_MODPROBE=y
# CONFIG_FEATURE_MODPROBE_BLACKLIST is not set
# CONFIG_DEPMOD is not set
# CONFIG_MODINFO is not set
# IPv6 removed entirely (decision 2026-11-22): telnetd/nc/wget/ifconfig IPv4 only
# CONFIG_FEATURE_IPV6 is not set
# microcom: serial terminal, not needed on the box
# CONFIG_MICROCOM is not set
# size (2026-11-28): no help texts (the applet list stays: busybox --list)
# CONFIG_SHOW_USAGE is not set
# CONFIG_FEATURE_VERBOSE_USAGE is not set
# CONFIG_FEATURE_COMPRESS_USAGE is not set
# no utmp/wtmp (no who/last); no su (root only)
# CONFIG_FEATURE_UTMP is not set
# CONFIG_FEATURE_WTMP is not set
# CONFIG_SU is not set
# awk without sin/cos/exp/log/sqrt/pow: no libm
# CONFIG_FEATURE_AWK_LIBM is not set
# no partitioning / formatting on the box
# CONFIG_FDISK is not set
# CONFIG_MKFS_VFAT is not set
# ntpd as a client only; no telnet client (telnetd stays); DHCP is networkd's
# CONFIG_FEATURE_NTPD_SERVER is not set
# CONFIG_TELNET is not set
# CONFIG_UDHCPC is not set

# size: applets not used by the init scripts, networkd, aliupdate or the regression tests
# CONFIG_TAR is not set
# CONFIG_GZIP is not set
# CONFIG_GUNZIP is not set
# CONFIG_ZCAT is not set
# CONFIG_AWK is not set
# CONFIG_SORT is not set
# CONFIG_UNIQ is not set
# CONFIG_TEE is not set
# CONFIG_TIME is not set
# CONFIG_TIMEOUT is not set
# CONFIG_WATCHDOG is not set
# CONFIG_NETSTAT is not set
# CONFIG_PIDOF is not set
# CONFIG_UPTIME is not set
# CONFIG_CLEAR is not set
# CONFIG_RESET is not set
# CONFIG_STRINGS is not set
# CONFIG_BLKID is not set
# CONFIG_FBSET is not set
# CONFIG_I2CDUMP is not set
# CONFIG_I2CTRANSFER is not set
# CONFIG_LOGGER is not set
# CONFIG_LOGREAD is not set
# CONFIG_SYSLOGD is not set
# CONFIG_ADDUSER is not set
# CONFIG_ADDGROUP is not set
# CONFIG_DELUSER is not set
# CONFIG_DELGROUP is not set
CONFIG_BASENAME=y
CONFIG_DIRNAME=y
# CONFIG_DU is not set
# CONFIG_FREE is not set
# CONFIG_NICE is not set
# CONFIG_READLINK is not set
# CONFIG_STTY is not set
# CONFIG_WHICH is not set
# CONFIG_WHOAMI is not set
# CONFIG_SEQ is not set
# CONFIG_TEST is not set
# CONFIG_TRUE is not set
# CONFIG_FALSE is not set
# CONFIG_ENV is not set
# CONFIG_DATE is not set
# CONFIG_MKTEMP is not set
# CONFIG_WGET is not set
# CONFIG_DF is not set
# CONFIG_SHA256SUM is not set
CONFIG_PS=y
# CONFIG_SYNC is not set
# CONFIG_USLEEP is not set
# CONFIG_TR is not set
# CONFIG_TAIL is not set
# CONFIG_HEAD is not set
# CONFIG_CHOWN is not set
# CONFIG_LSUSB is not set
CONFIG_FEATURE_EDITING=y
CONFIG_FEATURE_EDITING_SAVEHISTORY=y
CONFIG_FEATURE_EDITING_FANCY_PROMPT=y
# CONFIG_FEATURE_EDITING_WINCH is not set
# CONFIG_FEATURE_REVERSE_SEARCH is not set
CONFIG_FEATURE_TAB_COMPLETION=y
# CONFIG_FEATURE_USERNAME_COMPLETION is not set
# CONFIG_FEATURE_LS_FILETYPES is not set
# CONFIG_FEATURE_LS_FOLLOWLINKS is not set
# CONFIG_FEATURE_LS_RECURSIVE is not set
# CONFIG_FEATURE_LS_WIDTH is not set
# CONFIG_FEATURE_LS_SORTFILES is not set
# CONFIG_FEATURE_LS_TIMESTAMPS is not set
# CONFIG_FEATURE_LS_USERNAME is not set
# CONFIG_FEATURE_LS_COLOR is not set
# CONFIG_FEATURE_LS_COLOR_IS_DEFAULT is not set
# CONFIG_FEATURE_SEAMLESS_XZ is not set
# CONFIG_FEATURE_SEAMLESS_LZMA is not set
# CONFIG_FEATURE_SEAMLESS_BZ2 is not set
# CONFIG_FEATURE_SEAMLESS_GZ is not set
# CONFIG_FEATURE_SUID is not set
# CONFIG_FEATURE_SUID_CONFIG is not set
# CONFIG_FEATURE_SUID_CONFIG_QUIET is not set
# CONFIG_FEATURE_INSTALLER is not set
# CONFIG_I2CDETECT is not set
# CONFIG_I2CSET is not set
# CONFIG_DMESG is not set
CONFIG_DMESG=y
# CONFIG_I2CGET is not set
# CONFIG_PING is not set
# CONFIG_WC is not set
# CONFIG_TOUCH is not set
# CONFIG_CMP is not set
CONFIG_PING=y
CONFIG_TOUCH=y
CONFIG_WC=y
# CONFIG_FLASH_LOCK is not set
# CONFIG_FLASH_UNLOCK is not set
# CONFIG_HALT is not set
# CONFIG_POWEROFF is not set
# CONFIG_PWD is not set
CONFIG_TAR=y
CONFIG_GUNZIP=y
CONFIG_ZCAT=y
CONFIG_SORT=y
CONFIG_UNIQ=y
CONFIG_TR=y
CONFIG_HEAD=y
CONFIG_TAIL=y
CONFIG_LESS=y
CONFIG_TEE=y
CONFIG_SEQ=y
CONFIG_PWD=y
CONFIG_WHICH=y
CONFIG_TEST=y
CONFIG_DATE=y
CONFIG_ENV=y
CONFIG_TRUE=y
CONFIG_FALSE=y
CONFIG_PIDOF=y
CONFIG_UPTIME=y
# CONFIG_WATCHDOG is not set
# CONFIG_SYSLOGD is not set
# CONFIG_LOGREAD is not set
# CONFIG_LOGGER is not set
CONFIG_CLEAR=y
CONFIG_RESET=y
CONFIG_SYNC=y
CONFIG_USLEEP=y
CONFIG_TIME=y
CONFIG_TIMEOUT=y
CONFIG_FREE=y
CONFIG_DF=y
CONFIG_DU=y

# requested 2026-12-03: ifconfig/route instead of ip (smaller), file tools, debugging and time applets
CONFIG_IFCONFIG=y
CONFIG_ROUTE=y
CONFIG_CP=y
CONFIG_MV=y
CONFIG_RMDIR=y
CONFIG_FIND=y
CONFIG_XARGS=y
CONFIG_ID=y
CONFIG_STAT=y
CONFIG_CUT=y
CONFIG_EXPR=y
CONFIG_DEVMEM=y
CONFIG_HEXDUMP=y
CONFIG_MD5SUM=y
CONFIG_LSMOD=y
CONFIG_RMMOD=y
CONFIG_TOP=y
CONFIG_NC=y
CONFIG_NSLOOKUP=y
CONFIG_NTPD=y
CONFIG_HWCLOCK=y
# CONFIG_IP is not set
# 2026-12-07: PID 1 is initd (userspace/initd): it mounts, sets the hostname, feeds the watchdog and runs login itself
# CONFIG_INIT is not set
# CONFIG_FEATURE_USE_INITTAB is not set
# CONFIG_GETTY is not set
# CONFIG_MDEV is not set
# CONFIG_HOSTNAME is not set
# 2026-12-07: no deflate compressor (gunzip/zcat stay); passwords: SHA-512 crypt only (no yescrypt)
# CONFIG_GZIP is not set
# CONFIG_USE_BB_CRYPT_YES is not set
# 2026-12-20: no CIFS and no loop devices (the kernel has neither CONFIG_CIFS nor BLK_DEV_LOOP)
# CONFIG_FEATURE_MOUNT_CIFS is not set
# CONFIG_FEATURE_MOUNT_LOOP is not set
# CONFIG_FEATURE_MOUNT_LOOP_CREATE is not set
# 2026-12-21: NO -mips16.  On this box (ALi C3503D, MIPS 4Kc) any MIPS16 code dies at its first instruction with SIGBUS
# although /proc/cpuinfo lists the mips16 ASE; busybox built with it crashed on every run.
# 2026-12-20: ONE busybox below 512 KiB (measured: 490 KB stripped; a single no-MMU exec block is 512 KiB for <= ~516 KB; 616 KB before)
# applets left out (one binary must stay below 512 KiB mapped, no-MMU exec needs one contiguous block): ntpd (86 KB, DNS+float)
# 2026-12-21: back in (517228 B; ~150 B of code to spare before the page boundary that would push the mapping over 512 KiB): passwd, dirname, less (no options), nslookup, dd SIGUSR1, set -x, TAB completion, aliases, fancy prompt,
# job control (HUSH_JOB).  Cut to make room: SHA-256/512 crypt (password hashes are MD5-crypt, $1$), stat -f and -c, the shadow file (the hash, when
# there is one, is in /etc/passwd), the history file (history is in memory only).  NOTE: the end of the mapping moves in 4 KiB steps (the
# data segment starts on the page after the code), so check every change with readelf -lW (max vaddr+memsz <= 524288).
# CONFIG_USE_BB_CRYPT_SHA is not set
# CONFIG_FEATURE_STAT_FILESYSTEM is not set
# CONFIG_FEATURE_SHADOWPASSWDS is not set
# CONFIG_FEATURE_STAT_FORMAT is not set
CONFIG_PASSWD=y
# CONFIG_NTPD is not set
# less (if ever enabled) and nslookup without their options (REGEXP +1.9 KB, FLAGS +1.1 KB, WINCH +1.0 KB, BRACKETS +0.6 KB, ...; NSLOOKUP_BIG +8.2 KB)
# CONFIG_FEATURE_LESS_ASK_TERMINAL is not set
# CONFIG_FEATURE_LESS_BRACKETS is not set
# CONFIG_FEATURE_LESS_DASHCMD is not set
# CONFIG_FEATURE_LESS_ENV is not set
# CONFIG_FEATURE_LESS_FLAGS is not set
# CONFIG_FEATURE_LESS_LINENUMS is not set
# CONFIG_FEATURE_LESS_MARKS is not set
# CONFIG_FEATURE_LESS_RAW is not set
# CONFIG_FEATURE_LESS_REGEXP is not set
# CONFIG_FEATURE_LESS_TRUNCATE is not set
# CONFIG_FEATURE_LESS_WINCH is not set
# CONFIG_FEATURE_NSLOOKUP_BIG is not set
# CONFIG_HUSH_SAVEHISTORY is not set
# CONFIG_FEATURE_EDITING_SAVEHISTORY is not set
# CONFIG_FEATURE_SH_HISTFILESIZE is not set
# CONFIG_FEATURE_NSLOOKUP_LONG_OPTIONS is not set
# CONFIG_FEATURE_NTPD_CONF is not set
# applet options not needed here (touch -d/-t/-r, mount label/fake/verbose/mtab, tar GNU options, login securetty/scripts, date compat/-I)
# CONFIG_FEATURE_TOUCH_SUSV3 is not set
# CONFIG_FEATURE_MOUNT_LABEL is not set
# CONFIG_FEATURE_MOUNT_FAKE is not set
# CONFIG_FEATURE_MOUNT_VERBOSE is not set
# CONFIG_FEATURE_MOUNT_OTHERTAB is not set
# CONFIG_FEATURE_TAR_LONG_OPTIONS is not set
# CONFIG_FEATURE_TAR_FROM is not set
# CONFIG_FEATURE_TAR_OLDGNU_COMPATIBILITY is not set
# CONFIG_FEATURE_TAR_OLDSUN_COMPATIBILITY is not set
# CONFIG_FEATURE_TAR_GNU_EXTENSIONS is not set
# CONFIG_FEATURE_TAR_TO_COMMAND is not set
# CONFIG_FEATURE_TAR_UNAME_GNAME is not set
# CONFIG_FEATURE_TAR_NOPRESERVE_TIME is not set
# CONFIG_FEATURE_SECURETTY is not set
# CONFIG_FEATURE_DATE_COMPAT is not set
# CONFIG_FEATURE_DATE_ISOFMT is not set
# CONFIG_FEATURE_UMOUNT_ALL is not set
# CONFIG_LOGIN_SCRIPTS is not set
# hush: no job control, history file, aliases, brace expansion, getopts, ulimit, bash-compat, ... (scripts of the SDK use none of them)
# CONFIG_HUSH_BASH_COMPAT is not set
# CONFIG_HUSH_BRACE_EXPANSION is not set
# CONFIG_HUSH_FUNCTION_KEYWORD is not set
# CONFIG_HUSH_RANDOM_SUPPORT is not set
# CONFIG_HUSH_GETOPTS is not set
# CONFIG_HUSH_ULIMIT is not set
# CONFIG_HUSH_TIMES is not set
# CONFIG_HUSH_HELP is not set
# CONFIG_HUSH_TYPE is not set
# CONFIG_HUSH_COMMAND is not set
# CONFIG_FEATURE_SH_MATH_BASE is not set
# CONFIG_FEATURE_SH_READ_FRAC is not set
# CONFIG_HUSH_LINENO_VAR is not set
# CONFIG_FEATURE_SH_EMBEDDED_SCRIPTS is not set
# CONFIG_HUSH_EXPORT_N is not set
# CONFIG_HUSH_NEED_FOR_SPEED is not set
# find/xargs/dd/sort/cp/gunzip options, nc extras, ifconfig/top/ps extras, fancy ping (nc -l and --long options stay)
# CONFIG_FEATURE_FIND_MTIME is not set
# CONFIG_FEATURE_FIND_ATIME is not set
# CONFIG_FEATURE_FIND_CTIME is not set
# CONFIG_FEATURE_FIND_MMIN is not set
# CONFIG_FEATURE_FIND_AMIN is not set
# CONFIG_FEATURE_FIND_CMIN is not set
# CONFIG_FEATURE_FIND_PERM is not set
# CONFIG_FEATURE_FIND_EXECUTABLE is not set
# CONFIG_FEATURE_FIND_XDEV is not set
# CONFIG_FEATURE_FIND_NEWER is not set
# CONFIG_FEATURE_FIND_INUM is not set
# CONFIG_FEATURE_FIND_SAMEFILE is not set
# CONFIG_FEATURE_FIND_EXEC_PLUS is not set
# CONFIG_FEATURE_FIND_EXEC_OK is not set
# CONFIG_FEATURE_FIND_USER is not set
# CONFIG_FEATURE_FIND_GROUP is not set
# CONFIG_FEATURE_FIND_PAREN is not set
# CONFIG_FEATURE_FIND_PRUNE is not set
# CONFIG_FEATURE_FIND_QUIT is not set
# CONFIG_FEATURE_FIND_EMPTY is not set
# CONFIG_FEATURE_FIND_PATH is not set
# CONFIG_FEATURE_FIND_REGEX is not set
# CONFIG_FEATURE_FIND_LINKS is not set
# CONFIG_FEATURE_XARGS_SUPPORT_CONFIRMATION is not set
# CONFIG_FEATURE_XARGS_SUPPORT_PARALLEL is not set
# CONFIG_FEATURE_XARGS_SUPPORT_ARGS_FILE is not set
# CONFIG_FEATURE_XARGS_SUPPORT_REPL_STR is not set
# CONFIG_FEATURE_DD_THIRD_STATUS_LINE is not set
# CONFIG_FEATURE_DD_IBS_OBS is not set
# CONFIG_FEATURE_SORT_BIG is not set
# CONFIG_FEATURE_CP_REFLINK is not set
# CONFIG_FEATURE_CP_LONG_OPTIONS is not set
# CONFIG_FEATURE_GUNZIP_LONG_OPTIONS is not set
# CONFIG_FEATURE_PRESERVE_HARDLINKS is not set
# CONFIG_NC_EXTRA is not set
# CONFIG_NC_110_COMPAT is not set
# CONFIG_FEATURE_IFCONFIG_SLIP is not set
# CONFIG_FEATURE_IFCONFIG_MEMSTART_IOADDR_IRQ is not set
# CONFIG_FEATURE_IFCONFIG_HW is not set
# CONFIG_FEATURE_IFCONFIG_BROADCAST_PLUS is not set
# CONFIG_FEATURE_TOP_INTERACTIVE is not set
# CONFIG_FEATURE_TOP_SMP_CPU is not set
# CONFIG_FEATURE_TOP_SMP_PROCESS is not set
# CONFIG_FEATURE_TOPMEM is not set
# CONFIG_FEATURE_TOP_DECIMALS is not set
# CONFIG_FEATURE_PS_TIME is not set
# CONFIG_FEATURE_PS_ADDITIONAL_COLUMNS is not set
# CONFIG_FEATURE_FANCY_PING is not set
