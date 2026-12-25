/* probe.h - what diskd knows about the block devices: sysfs, the first 4 KiB of each device (file system
 * signature), /proc/mounts and /proc/filesystems.  Read only; no function here writes to a device.
 * Every path is prefixed with the root given by probe_root() ("" on the board, a test tree with -R).
 * Thread-safe: no static state apart from the root (set once, before the threads start).
 */
#ifndef DISKD_PROBE_H
#define DISKD_PROBE_H

#include <stddef.h>

#define NAME_MAX_D	32		/* device name with the NUL: [A-Za-z0-9_-]+, at most 31 bytes */
#define PATH_MAX_D	128		/* mountpoint with the NUL */
#define DEV_MAX		48		/* block entries of one scan */
#define HEAD_BYTES	4096		/* what is read from a device for its signature */

enum fstype { FS_UNKNOWN, FS_EXT2, FS_EXT3, FS_EXT4, FS_VFAT, FS_EXFAT, FS_NTFS };
enum fsstate { ST_UNKNOWN, ST_CLEAN, ST_DIRTY };
enum devtype { TY_UNKNOWN, TY_ROTATING, TY_FLASH };

/* one entry of /sys/class/block (a partition or a whole disk) */
struct bent {
	char name[NAME_MAX_D];
	char disk[NAME_MAX_D];		/* the whole disk (its own name for a disk) */
	int is_part;
	int has_parts;			/* a disk with partitions: not a device itself */
	unsigned long long size;	/* 512-byte sectors */
};

struct devinfo {
	char name[NAME_MAX_D];
	char disk[NAME_MAX_D];
	int is_part;
	unsigned long long size_bytes;
	enum fstype fs;
	enum fsstate state;
	enum devtype type;
	char label[33];
	char uuid[40];
	char vendor[16];
	char model[24];
	int mounted;
	int ro;
	char mountpoint[PATH_MAX_D];	/* "" when not mounted */
};

void probe_root(const char *root);
const char *probe_root_get(void);

const char *fs_name(enum fstype t);
const char *state_name(enum fsstate s);
const char *type_name(enum devtype t);

int valid_name(const char *s);				/* a device name: [A-Za-z0-9_-]+, at most 31 bytes */
int disk_of(const char *name, char *disk, size_t n);	/* the whole disk of a partition name (sda1 -> sda) */
int disk_has_parts(const char *disk);			/* 1: some partition of this disk exists */
int scan_blocks(struct bent *b, int max);		/* returns the count (-1: no /sys/class/block) */
int node_exists(const char *name);			/* /dev/NAME is there */

/* the device's facts; -1 when sysfs does not know it.  No signature (fs unknown) when the node cannot be read. */
int fill_info(const char *name, struct devinfo *d);
/* 1: $LogFile of the NTFS volume is empty or closed; 0: unfinished, or it cannot be read */
int ntfs_journal_clean(const char *name);
int devinfo_format(char *b, size_t n, const struct devinfo *d);	/* the device line (no newline) */

#define MNT_F_RO	1u		/* the mount flags of mount_find */
#define MNT_F_NOATIME	2u
#define MNT_F_SYNC	4u
#define MNT_F_NODIRATIME 8u

/* /proc/mounts: the mount of a device (by name: source /dev/NAME) or of a mountpoint.  1 found, 0 not.
 * src (may be NULL) gets the source, mp the mountpoint (both NUL-terminated, truncated), fl (may be NULL) the
 * MNT_F_ flags of the mount's options. */
int mount_find(const char *key, int by_dev, char *src, size_t srcn, char *mp, size_t mpn, unsigned *fl);

int fs_supported(const char *type);			/* the kernel lists this file system type */
int mp_valid(const char *s);				/* an absolute mountpoint: no "." / ".." / empty parts */
int mp_is_free(const char *mp);				/* absent, or an empty directory that is not a mountpoint */
void copy_str(char *d, size_t n, const char *s);	/* strlcpy: NUL-terminated, cut to fit */
void clean_token(char *d, size_t n, const char *s, size_t len);	/* printable, no blanks: blanks become '_' */

#endif
