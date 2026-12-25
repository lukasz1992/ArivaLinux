/*
 * probe.c - read-only facts about the block devices (probe.h).  Signatures:
 *   ext2/3/4   magic 0xEF53 at 0x438; state bit 0 (VALID) and incompat needs_recovery (0x4) -> dirty;
 *              ext4 when incompat extents (0x40), 64bit (0x80) or flex_bg (0x200); ext3 when compat has_journal (0x4)
 *   exFAT      "EXFAT   " at 3; VolumeFlags (0x6A) bit 1 = dirty; serial (0x64) -> uuid XXXX-XXXX
 *   NTFS       "NTFS    " at 3; the dirty flag is in $Volume, not read: state unknown; serial (0x48) -> uuid
 *   FAT12/16/32 boot sector 0x55AA, sane BPB; FAT32 when "FAT32   " at 0x52 and FATSz16 = 0; the dirty bit is
 *              bit 0 of BS_Reserved1 (0x41 for FAT32, 0x25 for FAT12/16), the Windows NT convention
 */
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "probe.h"
#include "util.h"

static const char *root = "";

void probe_root(const char *r)
{
	root = r;
}

const char *probe_root_get(void)
{
	return root;
}

const char *fs_name(enum fstype t)
{
	static const char *const n[] = { "unknown", "ext2", "ext3", "ext4", "vfat", "exfat", "ntfs" };

	return n[t];
}

const char *state_name(enum fsstate s)
{
	return s == ST_CLEAN ? "clean" : s == ST_DIRTY ? "dirty" : "unknown";
}

const char *type_name(enum devtype t)
{
	return t == TY_ROTATING ? "rotating" : t == TY_FLASH ? "flash" : "unknown";
}

static unsigned int le16(const unsigned char *p)
{
	return p[0] | (p[1] << 8);
}

static unsigned long le32(const unsigned char *p)
{
	return (unsigned long)p[0] | ((unsigned long)p[1] << 8) | ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24);
}

int valid_name(const char *s)
{
	size_t n = 0;

	if (!*s)
		return 0;
	for (; *s; s++, n++) {
		if (n >= NAME_MAX_D - 1)
			return 0;
		if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
		      *s == '-' || *s == '_'))
			return 0;
	}
	return 1;
}

/* the whole file (small sysfs values), without the trailing blanks; -1 when it cannot be read */
static int rd(const char *path, char *b, size_t n)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t r;

	if (fd < 0)
		return -1;
	r = read(fd, b, n - 1);
	close(fd);
	if (r < 0)
		return -1;
	while (r > 0 && (b[r - 1] == '\n' || b[r - 1] == ' ' || b[r - 1] == '\t'))
		r--;
	b[r] = 0;
	return (int)r;
}

int disk_of(const char *name, char *disk, size_t n)
{
	size_t l = strlen(name), k = l;

	while (k > 0 && name[k - 1] >= '0' && name[k - 1] <= '9')
		k--;
	/* mmcblk0p1, nvme0n1p1: the "p" before the partition number belongs to the separator */
	if (k >= 2 && k < l && name[k - 1] == 'p' && name[k - 2] >= '0' && name[k - 2] <= '9')
		k--;
	if (k == 0 || k == l)
		k = l;
	if (k + 1 > n)
		return -1;
	memcpy(disk, name, k);
	disk[k] = 0;
	return 0;
}

struct hasparts {
	const char *disk;
	int found;
};

static int part_of(const char *name, void *arg)
{
	struct hasparts *h = arg;
	char p[1024], dn[NAME_MAX_D];
	char dir[256];

	if (!valid_name(name))
		return 0;
	fmt(dir, sizeof dir, "%s/sys/class/block", root);
	fmt(p, sizeof p, "%s/%s/partition", dir, name);
	if (access(p, F_OK) == 0 && disk_of(name, dn, sizeof dn) == 0 && !strcmp(dn, h->disk))
		h->found = 1;
	return h->found;
}

int disk_has_parts(const char *disk)
{
	char dir[256];
	struct hasparts h = { disk, 0 };

	fmt(dir, sizeof dir, "%s/sys/class/block", root);
	each_dirent(dir, part_of, &h);
	return h.found;
}

struct scan {
	struct bent *b;
	int max;
	int n;
	char dir[256];
};

static int scan_one(const char *name, void *arg)
{
	struct scan *sc = arg;
	struct bent *x;
	char p[1024], s[32];

	if (sc->n >= sc->max)
		return 1;
	if (!valid_name(name))
		return 0;
	if (name[0] != 's' || name[1] != 'd' || name[2] < 'a' || name[2] > 'z')
		return 0;		/* SCSI disks only (USB sticks and disks): not mtdblock (the flash), ram, loop */
	x = &sc->b[sc->n];
	fmt(p, sizeof p, "%s/%s/size", sc->dir, name);
	if (rd(p, s, sizeof s) < 0)
		return 0;
	if (!dec_u64(s, &x->size) || !x->size)	/* an empty card reader slot, say */
		return 0;
	copy_str(x->name, sizeof x->name, name);
	fmt(p, sizeof p, "%s/%s/partition", sc->dir, name);
	x->is_part = access(p, F_OK) == 0;
	x->has_parts = 0;
	if (x->is_part) {
		if (disk_of(x->name, x->disk, sizeof x->disk))
			return 0;
	} else {
		copy_str(x->disk, sizeof x->disk, x->name);
	}
	sc->n++;
	return 0;
}

int scan_blocks(struct bent *b, int max)
{
	struct scan sc;
	int i, j;

	sc.b = b;
	sc.max = max;
	sc.n = 0;
	fmt(sc.dir, sizeof sc.dir, "%s/sys/class/block", root);
	if (each_dirent(sc.dir, scan_one, &sc) < 0)
		return -1;
	for (i = 0; i < sc.n; i++)
		if (b[i].is_part)
			for (j = 0; j < sc.n; j++)
				if (!b[j].is_part && !strcmp(b[j].name, b[i].disk))
					b[j].has_parts = 1;
	return sc.n;
}

int node_exists(const char *name)
{
	char p[256];
	struct stat st;

	fmt(p, sizeof p, "%s/dev/%s", root, name);
	return stat(p, &st) == 0;
}

void copy_str(char *d, size_t n, const char *s)
{
	if (!n)
		return;
	while (n > 1 && *s) {
		*d++ = *s++;
		n--;
	}
	*d = 0;
}

/* a text field of a signature: printable, blanks replaced, trailing blanks dropped */
void clean_token(char *d, size_t n, const char *s, size_t len)
{
	size_t i, o = 0;

	if (!n)
		return;
	for (i = 0; i < len && s[i]; i++) {
		unsigned char c = (unsigned char)s[i];

		if (o + 1 >= n)
			break;
		d[o++] = (c > 0x20 && c < 0x7F) ? (char)c : '_';
	}
	while (o && d[o - 1] == '_')
		o--;
	d[o] = 0;
}

static void uuid_hex(char *d, const unsigned char *p)
{
	static const char hx[] = "0123456789abcdef";
	int i, o = 0;

	for (i = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10)
			d[o++] = '-';
		d[o++] = hx[p[i] >> 4];
		d[o++] = hx[p[i] & 15];
	}
	d[o] = 0;
}

/* FAT serial: XXXX-XXXX */
static void serial_fat(char *d, unsigned long v)
{
	static const char hx[] = "0123456789ABCDEF";
	int i, o = 0;

	for (i = 28; i >= 0; i -= 4) {
		d[o++] = hx[(v >> i) & 15];
		if (i == 16)
			d[o++] = '-';
	}
	d[o] = 0;
}

static void probe_fs(const unsigned char *b, size_t n, struct devinfo *d)
{
	d->fs = FS_UNKNOWN;
	d->state = ST_UNKNOWN;
	d->label[0] = 0;
	d->uuid[0] = 0;
	if (n >= 0x488 && le16(b + 0x438) == 0xEF53) {
		unsigned int st = le16(b + 0x43A);
		unsigned long compat = le32(b + 0x45C), incompat = le32(b + 0x460);

		d->fs = (incompat & (0x40 | 0x80 | 0x200)) ? FS_EXT4 : (compat & 0x4) ? FS_EXT3 : FS_EXT2;
		d->state = ((st & 1) && !(incompat & 0x4)) ? ST_CLEAN : ST_DIRTY;
		uuid_hex(d->uuid, b + 0x468);
		clean_token(d->label, sizeof d->label, (const char *)b + 0x478, 16);
		return;
	}
	if (n < 512 || b[510] != 0x55 || b[511] != 0xAA)
		return;
	if (!memcmp(b + 3, "EXFAT   ", 8)) {
		d->fs = FS_EXFAT;
		d->state = (le16(b + 0x6A) & 2) ? ST_DIRTY : ST_CLEAN;
		serial_fat(d->uuid, le32(b + 0x64));
		return;
	}
	if (!memcmp(b + 3, "NTFS    ", 8)) {
		static const char hx[] = "0123456789ABCDEF";
		unsigned long lo = le32(b + 0x48), hi = le32(b + 0x4C);
		int i, o = 0;

		d->fs = FS_NTFS;
		for (i = 60; i >= 0; i -= 4) {
			unsigned long v = i >= 32 ? hi : lo;

			d->uuid[o++] = hx[(v >> (i & 31)) & 15];
		}
		d->uuid[o] = 0;
		return;
	}
	{
		unsigned int bps = le16(b + 0x0B), fsz16 = le16(b + 0x16);
		unsigned int spc = b[0x0D], nfats = b[0x10];
		int fat32, fat1x;

		if (!(bps == 512 || bps == 1024 || bps == 2048 || bps == 4096))
			return;
		if (!spc || (spc & (spc - 1)) || nfats < 1 || nfats > 2)
			return;
		fat32 = !fsz16 && !memcmp(b + 0x52, "FAT32   ", 8);
		fat1x = !fat32 && !memcmp(b + 0x36, "FAT", 3);
		if (!fat32 && !fat1x)
			return;
		d->fs = FS_VFAT;
		if (fat32) {
			d->state = (b[0x41] & 1) ? ST_DIRTY : ST_CLEAN;
			serial_fat(d->uuid, le32(b + 0x43));
			clean_token(d->label, sizeof d->label, (const char *)b + 0x47, 11);
		} else {
			d->state = (b[0x25] & 1) ? ST_DIRTY : ST_CLEAN;
			serial_fat(d->uuid, le32(b + 0x27));
			clean_token(d->label, sizeof d->label, (const char *)b + 0x2B, 11);
		}
		if (!strcmp(d->label, "NO_NAME"))
			d->label[0] = 0;
	}
}

static int read_head(const char *name, unsigned char *buf, size_t n)
{
	char p[256];
	int fd;
	size_t got = 0;
	ssize_t r;

	fmt(p, sizeof p, "%s/dev/%s", root, name);
	fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	while (got < n) {
		r = read(fd, buf + got, n - got);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		got += (size_t)r;
	}
	close(fd);
	return (int)got;
}

static int read_at(int fd, unsigned char *buf, size_t n, unsigned long long pos)
{
	return pread(fd, buf, n, (off_t)pos) == (ssize_t)n ? 0 : -1;
}

/* the restart page at the start of b: its sequence number, and whether it says the volume was closed; -1: not one */
static int restart_page(const unsigned char *b, unsigned long long *lsn)
{
	unsigned int ra;

	if (memcmp(b, "RSTR", 4) && memcmp(b, "CHKD", 4))
		return -1;
	ra = le16(b + 0x18);
	if (ra > 512 - 18)			/* all of it before the end of the first sector (its update sequence word) */
		return -1;
	*lsn = le32(b + ra) | (unsigned long long)le32(b + ra + 4) << 32;
	return le16(b + ra + 12) == 0xffff || (le16(b + ra + 14) & 2);	/* no client, or RESTART_VOLUME_IS_CLEAN */
}

static int journal_clean(int fd, unsigned char *b)
{
	unsigned long long cs, rsz, pos, lsn0, lsn1, lcn = 0;
	unsigned int off, len, i, n, usa, second = 4096;
	int c0, c1, empty;

	if (read_at(fd, b, 512, 0) || memcmp(b + 3, "NTFS    ", 8))
		return 0;
	cs = b[13] > 0x80 ? 1ULL << ((256 - b[13]) & 31) : b[13];
	cs *= le16(b + 11);
	rsz = b[64] >= 0x80 ? 1ULL << ((256 - b[64]) & 31) : b[64] * cs;
	if (!cs || rsz < 512 || rsz > 4096)
		return 0;
	pos = (le32(b + 48) | (unsigned long long)le32(b + 52) << 32) * cs + 2 * rsz;	/* MFT record 2: $LogFile */
	if (read_at(fd, b, rsz, pos) || memcmp(b, "FILE", 4))
		return 0;
	usa = le16(b + 4);
	n = le16(b + 6);
	if (!n || usa + 2 * n > rsz || (n - 1) * 512 > rsz)
		return 0;
	for (i = 1; i < n; i++)
		memcpy(b + i * 512 - 2, b + usa + 2 * i, 2);
	for (off = le16(b + 20);; off += len) {		/* the unnamed $DATA attribute, not resident */
		if (off + 64 > rsz || le32(b + off) == 0xffffffffUL)
			return 0;
		len = le32(b + off + 4);
		if (len < 24 || len > rsz - off)
			return 0;
		if (le32(b + off) == 0x80 && b[off + 8] && !b[off + 9])
			break;
	}
	off += le16(b + off + 32);			/* its first run: length, cluster */
	if (off + 17 > rsz || !(b[off] >> 4) || (b[off] >> 4) > 8 || (b[off] & 15) > 8)
		return 0;
	n = b[off] >> 4;
	for (i = 0; i < n; i++)
		lcn |= (unsigned long long)b[off + 1 + (b[off] & 15) + i] << (8 * i);
	pos = lcn * cs;
	if (read_at(fd, b, 512, pos))
		return 0;
	empty = le32(b) == 0xffffffffUL;
	c0 = restart_page(b, &lsn0);
	if (c0 >= 0 && le32(b + 16) >= 512 && le32(b + 16) <= 65536)
		second = le32(b + 16);			/* the system page size */
	if (read_at(fd, b, 512, pos + second))
		return 0;
	empty &= le32(b) == 0xffffffffUL;
	c1 = restart_page(b, &lsn1);
	if (c1 >= 0 && (c0 < 0 || lsn1 > lsn0))
		c0 = c1;
	return empty || c0 == 1;
}

int ntfs_journal_clean(const char *name)
{
	unsigned char b[4096];			/* on the stack: free() would pull in the whole allocator of musl */
	char p[256];
	int fd, ok;

	fmt(p, sizeof p, "%s/dev/%s", root, name);
	fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	ok = journal_clean(fd, b);
	close(fd);
	return ok;
}

int fill_info(const char *name, struct devinfo *d)
{
	char p[1024], s[64];
	unsigned char head[HEAD_BYTES];
	unsigned long long sec;
	unsigned fl = 0;
	int n;

	memset(d, 0, sizeof *d);
	if (!valid_name(name))
		return -1;
	strcpy(d->name, name);
	fmt(p, sizeof p, "%s/sys/class/block/%s/size", root, name);
	if (rd(p, s, sizeof s) < 0)
		return -1;
	if (!dec_u64(s, &sec))
		sec = 0;
	d->size_bytes = sec * 512ULL;
	fmt(p, sizeof p, "%s/sys/class/block/%s/partition", root, name);
	d->is_part = access(p, F_OK) == 0;
	if (d->is_part) {
		if (disk_of(name, d->disk, sizeof d->disk))
			return -1;
	} else {
		strcpy(d->disk, name);
	}
	fmt(p, sizeof p, "%s/sys/block/%s/queue/rotational", root, d->disk);
	if (rd(p, s, sizeof s) >= 0)
		d->type = !strcmp(s, "1") ? TY_ROTATING : !strcmp(s, "0") ? TY_FLASH : TY_UNKNOWN;
	fmt(p, sizeof p, "%s/sys/block/%s/device/vendor", root, d->disk);
	if (rd(p, s, sizeof s) >= 0)
		clean_token(d->vendor, sizeof d->vendor, s, strlen(s));
	fmt(p, sizeof p, "%s/sys/block/%s/device/model", root, d->disk);
	if (rd(p, s, sizeof s) >= 0)
		clean_token(d->model, sizeof d->model, s, strlen(s));
	d->mounted = mount_find(name, 1, NULL, 0, d->mountpoint, sizeof d->mountpoint, &fl);
	d->ro = d->mounted && (fl & MNT_F_RO) ? 1 : 0;
	n = read_head(name, head, sizeof head);
	if (n > 0)
		probe_fs(head, (size_t)n, d);
	return 0;
}

int devinfo_format(char *b, size_t n, const struct devinfo *d)
{
	char mp[PATH_MAX_D];
	int i;

	if (d->mounted) {
		for (i = 0; d->mountpoint[i]; i++)	/* a blank would split the token */
			mp[i] = d->mountpoint[i] == ' ' ? '_' : d->mountpoint[i];
		mp[i] = 0;
	} else {
		strcpy(mp, "-");
	}
	return fmt(b, n, "dev=%s disk=%s size_bytes=%llu fs=%s label=%s uuid=%s type=%s state=%s "
			"mounted=%s mountpoint=%s ro=%d vendor=%s model=%s",
			d->name, d->disk, d->size_bytes, fs_name(d->fs), d->label, d->uuid, type_name(d->type),
			state_name(d->state), d->mounted ? "yes" : "no", mp, d->mounted ? d->ro : 0,
			d->vendor, d->model);
}

/* unescapes the octal escapes of /proc/mounts (\040 is a blank) in place */
static void unescape(char *s)
{
	char *o = s;

	while (*s) {
		if (s[0] == '\\' && s[1] >= '0' && s[1] <= '7' && s[2] >= '0' && s[2] <= '7' && s[3] >= '0' && s[3] <= '7') {
			*o++ = (char)(((s[1] - '0') << 6) | ((s[2] - '0') << 3) | (s[3] - '0'));
			s += 4;
		} else {
			*o++ = *s++;
		}
	}
	*o = 0;
}

/* a token of a list (sep ',' for options, 0 for whitespace separated) */
static int has_tok(const char *s, const char *tok, int sep)
{
	size_t n = strlen(tok);

	for (;;) {
		const char *e;

		if (sep) {
			while (*s == sep)
				s++;
		} else {
			while (*s == ' ' || *s == '\t' || *s == '\n')
				s++;
		}
		if (!*s)
			return 0;
		e = s;
		while (*e && (sep ? *e != sep && *e != '\n' : (*e != ' ' && *e != '\t' && *e != '\n')))
			e++;
		if ((size_t)(e - s) == n && !memcmp(s, tok, n))
			return 1;
		s = e;
	}
}

struct mfind {
	const char *key;
	int by_dev;
	char *src;
	size_t srcn;
	char *mp;
	size_t mpn;
	unsigned *fl;
	int found;
};

/* one line of /proc/mounts: source, mountpoint, type, options (blank separated; 4 fields at least) */
static int mount_line(char *l, void *arg)
{
	struct mfind *m = arg;
	char *tok[4], *p = l;
	int k = 0;

	while (k < 4) {
		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			break;
		tok[k++] = p;
		while (*p && *p != ' ' && *p != '\t')
			p++;
		if (*p)
			*p++ = 0;
	}
	if (k < 4)
		return 0;
	unescape(tok[0]);
	unescape(tok[1]);
	if (!(m->by_dev ? (!strncmp(tok[0], "/dev/", 5) && !strcmp(tok[0] + 5, m->key)) : !strcmp(tok[1], m->key)))
		return 0;
	m->found = 1;
	if (m->src && m->srcn)
		copy_str(m->src, m->srcn, tok[0]);
	if (m->mp && m->mpn)
		copy_str(m->mp, m->mpn, tok[1]);
	if (m->fl) {
		*m->fl = 0;
		if (has_tok(tok[3], "ro", ','))
			*m->fl |= MNT_F_RO;
		if (has_tok(tok[3], "noatime", ','))
			*m->fl |= MNT_F_NOATIME;
		if (has_tok(tok[3], "sync", ','))
			*m->fl |= MNT_F_SYNC;
		if (has_tok(tok[3], "nodiratime", ','))
			*m->fl |= MNT_F_NODIRATIME;
	}
	return 1;
}

int mount_find(const char *key, int by_dev, char *src, size_t srcn, char *mp, size_t mpn, unsigned *fl)
{
	struct mfind m = { key, by_dev, src, srcn, mp, mpn, fl, 0 };
	char path[256];

	fmt(path, sizeof path, "%s/proc/mounts", root);
	each_line(path, mount_line, &m);
	return m.found;
}

struct fsfind {
	const char *type;
	int found;
};

static int fs_line(char *l, void *arg)
{
	struct fsfind *f = arg;

	return f->found = has_tok(l, f->type, 0);
}

int fs_supported(const char *type)
{
	struct fsfind f = { type, 0 };
	char path[256];

	fmt(path, sizeof path, "%s/proc/filesystems", root);
	each_line(path, fs_line, &f);
	return f.found;
}

int mp_valid(const char *s)
{
	const char *p;
	size_t l = strlen(s);

	if (s[0] != '/' || l < 2 || l >= PATH_MAX_D || s[l - 1] == '/')
		return 0;
	for (p = s; *p; p++)
		if (*p <= 0x20 || *p >= 0x7F)
			return 0;
	for (p = s + 1; *p;) {
		const char *e = strchr(p, '/');
		size_t cl = e ? (size_t)(e - p) : strlen(p);

		if (cl == 0 || (cl == 1 && p[0] == '.') || (cl == 2 && p[0] == '.' && p[1] == '.'))
			return 0;
		if (!e)
			break;
		p = e + 1;
	}
	return 1;
}

static int any_entry(const char *name, void *arg)
{
	(void)name;
	*(int *)arg = 0;
	return 1;
}

int mp_is_free(const char *mp)
{
	struct stat st;
	int empty = 1, r;

	if (stat(mp, &st)) {
		return errno == ENOENT;
	}
	if (!S_ISDIR(st.st_mode))
		return 0;
	if (mount_find(mp, 0, NULL, 0, NULL, 0, NULL))
		return 0;
	r = each_dirent(mp, any_entry, &empty);
	return r >= 0 && empty;
}
