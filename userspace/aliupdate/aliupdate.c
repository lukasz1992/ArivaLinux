/*
 * aliupdate: writes and backs up the flash of an ALi C3503D box from Linux, through its MTD partitions.
 *
 *   aliupdate [-c] [-p] [-d] FILE [PARTITION...]  write FILE (a local file: USB stick, copied over telnet, ...)
 *   aliupdate -w OUTPUT [PARTITION...]          back up: no PARTITION = the whole flash as one image file OUTPUT;
 *                                               with PARTITIONs, OUTPUT is a directory and each goes to <name>.bin;
 *                                               maincode goes as chunk + 0xFF pad + rootfs squashfs (when there is one)
 *     -c  check only, write nothing
 *     -p  preserve the configuration (rootfs_data: Wi-Fi, passwords, everything changed in the running system).
 *         Without it a write that brings a rootfs empties rootfs_data: the box starts as new.
 *     -d  delete FILE when the flash holds it: after a write that passed its check (before the restart), or when nothing
 *         had to be written.  A disk mounted read-only is made writable for that.  A failed write keeps FILE; a FILE that
 *         cannot be deleted is only reported.
 *
 * After a write that changed something the box restarts.  The running system has its root (a squashfs in the maincode
 * partition) mounted: from now on its reads give the new file system's bytes where the old one's are expected, or old
 * copies from the page cache and the block cache in the video pool.  So there is no way to
 * write without the restart.  Nothing changed (the flash holds all of FILE already) or a failure: no restart.
 *
 * What FILE is, and where it goes, is found out from the file:
 *   - ALi chunks (dist/<board>/maincode.abs): a chain from offset 0, each 128-byte big-endian header = ID, LENGTH,
 *     SPAN to the next chunk, CRC-32/MPEG-2 over +16..+16+LENGTH, name.  Each chunk goes to the partition of its name
 *     (case ignored); a chunk whose span points past the end of the file is the last one.
 *   - a whole flash image (exactly as long as the flash, e.g. a backup made with -w): the chain must be whole and
 *     every chunk with a CRC must pass, every read-only partition must hold the same bytes as this box's flash (a
 *     backup of another box or layout is refused), then each partition gets its own range of the image by address
 *     (/sys/class/mtd/mtdN/offset) - on the A54 the userdb chunk header sits at the end of defaultdb, so chunk names
 *     cannot place it.
 *   - anything else is a raw partition image: the partition is the one PARTITION given, else the one the file is
 *     named after (userdb.bin -> userdb, what -w writes), else the only writable partition of exactly that size.
 *     maincode is never written raw: only a maincode chunk that passes the checks below goes there.
 * PARTITIONs given with a chunk file or a whole image limit the write to them; a listed partition that is read-only
 * or not in the file is an error.  Without them every writable partition the file holds is written and read-only
 * ones are reported and left alone.  Everything is checked first - bounds, CRC (a chunk marked NCRC carries none: not
 * checked, as the loader does), size against the partition, and for maincode: ID, a CRC, and the same span as the
 * maincode header now in flash (the loader follows the span to the next chunk, which is not rewritten) - and nothing
 * is written unless all passed.
 * The rootfs (docs/rootfs-layout.md): a squashfs (magic "hsqs") after the maincode chunk, at the first 0x10000 boundary
 * after the chunk stream, is a second job in the maincode partition at that offset.  Its length is bytes_used rounded up
 * to 0x10000 (the 0xFF pad comes from the file or from this program); it never reaches the next chunk's erase block
 * (maincode_end, from the chunk span) and is refused if it would.  The rootfs job is written first, then the chunk: while
 * the squashfs is written the old chunk is still valid, so the loader boots the old kernel and a power loss leaves a
 * box that starts the rescue initramfs (telnet, UART); the other order would leave a bad chunk CRC, which the loader
 * does not boot.  The area after the squashfs is rootfs_data (jffs2, the
 * configuration): emptied, or with -p kept, see move_data and clear_data.  A whole image takes
 * its maincode the same way (chunk + rootfs, not the jffs2 after it).  The partitions rootfs and rootfs_data are
 * read-only here.
 *
 * Each partition is then written erase block by erase block: a block that already holds the same bytes is neither
 * erased nor written; a changed one is erased, written and read back; bytes of the last block past the end of a chunk
 * keep what the flash held.  The block with the chunk header goes last, and only if the CRC of the bytes just written
 * (not of an earlier read of the file) matches: an interrupted or failed write leaves the old header, whose CRC no
 * longer matches, never a new header over a partly written chunk.  Files are read and written in pieces: on this
 * no-MMU box an 8 MB image does not fit one contiguous allocation.  A backup never overwrites an existing file, holds
 * 0xFF in the gaps between partitions, and is read back and compared with the flash.
 * Exit status: 0 done (or nothing to do), 1 refused or failed, 2 usage.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>
#include <signal.h>
#include <mtd/mtd-user.h>
#include "out.h"

#define HDR		128
#define NCRC		0x4E435243u
#define MAIN_ID		0x01FE0101u
#define MAX_PART	16
#define MAX_JOBS	(2 * MAX_PART)	/* a maincode chunk gives two: rootfs and chunk */
#define PIECE		0x10000
#define BLK_SPARE	4096

#ifndef MTD_DEV				/* the host test (userspace/aliupdate/test) puts a file here */
#define MTD_DEV		"/dev/mtd%d"
#endif

struct part {
	int idx;
	char name[32];
	uint32_t off, size, erase;
	int writable, selected, planned;
};

struct job {
	struct part *p;
	uint32_t off, len;		/* in the file */
	uint32_t at;			/* in the partition */
	int rfs;			/* the rootfs squashfs (its old end is reported) */
	int crc;			/* a chunk with a CRC starts at off: its CRC is checked again on the bytes written */
	uint8_t hdr[16];		/* ID, LENGTH, SPAN, CRC of that chunk, as checked */
};

struct rootfs {
	uint32_t at, len, used;		/* partition offset, length rounded to PIECE, bytes_used */
};

static struct part parts[MAX_PART], *mainp;
static int nparts, nselected;
static int img_fd = -1;
static uint32_t img_len;
static int keep;			/* -p: the configuration (rootfs_data) stays */
static int del;			/* -d: FILE is deleted when the flash holds it */
static uint32_t touched;		/* blocks erased or written by this run */
static uint8_t piece[PIECE], piece2[PIECE];

/* erase-block buffers straight from mmap, asked for one page larger: no-MMU needs them contiguous, and only from
 * order 5 (above 64 KiB) may the kernel take them from the Movable zone (patch 0017), which keeps its large blocks on
 * a system that has been running; the extra page goes back to it at once (nr_trim_pages) */
static uint8_t *blk_get(uint32_t n)
{
	void *p = mmap(NULL, n + BLK_SPARE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return p == MAP_FAILED ? NULL : p;
}

/* The three blocks a write works in, taken once before anything is erased and kept until the program ends: a system whose
 * rootfs has just been replaced may have no memory left for them, and a half-done update cannot always be run again */
static uint8_t *bufs[3];

static int take_bufs(const struct job *jobs, int njobs)
{
	uint32_t blk = 0;
	int i;

	for (i = 0; i < njobs; i++)
		if (jobs[i].p->erase > blk)
			blk = jobs[i].p->erase;
	for (i = 0; i < 3; i++)
		if (!(bufs[i] = blk_get(blk)))
			return -1;
	return 0;
}

static uint32_t be32(const uint8_t *b) { return (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3]; }
static uint32_t le32(const uint8_t *b) { return (uint32_t)b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24; }

/* CRC-32/MPEG-2: poly 0x04C11DB7, init 0xFFFFFFFF, MSB first, no final xor (the loader's, tools/mkabs.py) */
static uint32_t crc_mpeg2(uint32_t crc, const uint8_t *p, uint32_t n)
{
	static uint32_t tab[256];
	uint32_t i, j;

	if (!tab[1])
		for (i = 0; i < 256; i++) {
			uint32_t c = i << 24;

			for (j = 0; j < 8; j++)
				c = c & 0x80000000u ? c << 1 ^ 0x04C11DB7u : c << 1;
			tab[i] = c;
		}
	while (n--)
		crc = crc << 8 ^ tab[(crc >> 24 ^ *p++) & 0xFF];
	return crc;
}

static int read_full(int fd, uint8_t *buf, uint32_t off, uint32_t n)
{
	uint32_t got = 0;

	while (got < n) {
		ssize_t r = pread(fd, buf + got, n - got, (off_t)(off + got));

		if (r <= 0)
			return -1;
		got += (uint32_t)r;
	}
	return 0;
}

static int write_full(int fd, const uint8_t *buf, uint32_t off, uint32_t n)
{
	uint32_t done = 0;

	while (done < n) {
		ssize_t r = pwrite(fd, buf + done, n - done, (off_t)(off + done));

		if (r <= 0)
			return -1;
		done += (uint32_t)r;
	}
	return 0;
}

/* job source: the file, 0xFF past its end (the rootfs pad) */
static int read_src(uint32_t off, uint8_t *buf, uint32_t n)
{
	uint32_t k = off < img_len ? (img_len - off < n ? img_len - off : n) : 0;

	if (k && read_full(img_fd, buf, off, k))
		return -1;
	memset(buf + k, 0xFF, n - k);
	return 0;
}

static int img_crc(uint32_t off, uint32_t n, uint32_t *crc)
{
	uint32_t c = 0xFFFFFFFFu;

	while (n) {
		uint32_t k = n < PIECE ? n : PIECE;

		if (read_full(img_fd, piece, off, k))
			return -1;
		c = crc_mpeg2(c, piece, k);
		off += k;
		n -= k;
	}
	*crc = c;
	return 0;
}

static int read_text(const char *path, char *buf, size_t n)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC), r;

	if (fd < 0)
		return -1;
	r = (int)read(fd, buf, n - 1);
	close(fd);
	if (r < 0)
		return -1;
	buf[r] = 0;
	return r;
}

/* /proc/mtd ("mtd3: 00450000 00010000 "maincode""); flags (MTD_WRITEABLE) and offset from /sys/class/mtd/mtdN */
static int load_parts(void)
{
	static char buf[2048];
	char *l, *next;

	if (read_text("/proc/mtd", buf, sizeof(buf)) < 0) {
		warn("aliupdate: /proc/mtd: %s\n", strerror(errno));
		return -1;
	}
	for (l = buf; l && *l && nparts < MAX_PART; l = next) {
		struct part *p = &parts[nparts];
		char *q, *e, *s, path[48], v[32];

		next = strchr(l, '\n');
		if (next)
			*next++ = 0;
		if (strncmp(l, "mtd", 3) || !(q = strchr(l, '"')) || !(e = strchr(q + 1, '"')) || !(s = strchr(l, ' ')))
			continue;			/* the header line */
		p->idx = atoi(l + 3);
		p->size = (uint32_t)strtoul(s + 1, &s, 16);
		p->erase = (uint32_t)strtoul(s, NULL, 16);
		*e = 0;
		fmt_sn(p->name, sizeof(p->name), "%s", q + 1);
		fmt_sn(path, sizeof(path), "/sys/class/mtd/mtd%d/flags", p->idx);
		p->writable = read_text(path, v, sizeof(v)) > 0 && (strtoul(v, NULL, 16) & MTD_WRITEABLE);
		fmt_sn(path, sizeof(path), "/sys/class/mtd/mtd%d/offset", p->idx);
		p->off = read_text(path, v, sizeof(v)) > 0 ? (uint32_t)strtoul(v, NULL, 0) : 0xFFFFFFFFu;
		if (!strcmp(p->name, "rootfs") || !strcmp(p->name, "rootfs_data"))
			p->writable = 0;	/* inside maincode: the rootfs comes with the chunk, jffs2 is never written here */
		if (p->erase)
			nparts++;
	}
	return 0;
}

static struct part *find_part(const char *name)
{
	int i;

	for (i = 0; i < nparts; i++)
		if (!strcasecmp(parts[i].name, name))
			return &parts[i];
	return NULL;
}

/* PARTITION arguments; none = all */
static int select_parts(char **names, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		struct part *p = find_part(names[i]);

		if (!p) {
			warn("aliupdate: no partition %s (see /proc/mtd)\n", names[i]);
			return -1;
		}
		p->selected = 1;
	}
	nselected = n;
	return 0;
}

static int wanted(const struct part *p) { return !nselected || p->selected; }

/* hdr: the first 16 bytes of a chunk with a CRC at off, NULL for none; at: offset in the partition; rfs: the rootfs
 * squashfs (its pad past the end of the file is 0xFF).  A maincode chunk gives two jobs, rootfs first. */
static int add_job(struct job *jobs, int *n, struct part *p, uint32_t off, uint32_t at, uint32_t len, const uint8_t *hdr,
		   int rfs)
{
	struct job *j = &jobs[*n];

	/* written erase block by erase block: a partition that does not end on a block boundary cannot be */
	if (*n >= MAX_JOBS || (!rfs && p->planned) || off > img_len || (!rfs && len > img_len - off) || at > p->size ||
	    len > p->size - at || p->size % p->erase) {
		warn("aliupdate: mtd%d %s: 0x%x bytes at 0x%x cannot be written there: refused\n", p->idx, p->name, len, off);
		return -1;
	}
	j->p = p;
	j->off = off;
	j->at = at;
	j->len = len;
	j->rfs = rfs;
	j->crc = hdr != NULL;
	if (hdr)
		memcpy(j->hdr, hdr, 16);
	if (!rfs)
		p->planned = 1;
	(*n)++;
	return 0;
}

/* squashfs after a maincode chunk of total bytes at file offset base (the chunk's span: maincode_end): 1 found, 0 none,
 * -1 refused.  fsize: the file, or the partition with base 0 when a backup looks at the flash. */
static int find_rootfs(int fd, uint32_t base, uint32_t fsize, uint32_t total, uint32_t span, uint32_t psize,
		       struct rootfs *r)
{
	uint8_t h[64];
	uint32_t at = (total + PIECE - 1) & ~(PIECE - 1), lim = psize, len;

	if (span && (span & ~(PIECE - 1)) < lim)
		lim = span & ~(PIECE - 1);
	if (base >= fsize || fsize - base < at || fsize - base - at < sizeof(h) || read_full(fd, h, base + at, sizeof(h)))
		return 0;
	if (memcmp(h, "hsqs", 4))
		return 0;
	r->used = le32(h + 40);
	if (le32(h + 44) || r->used < 96 || r->used > fsize - base - at) {
		warn("aliupdate: rootfs at 0x%x: bytes_used 0x%x, not in the file: refused\n", at, r->used);
		return -1;
	}
	len = (r->used + PIECE - 1) & ~(PIECE - 1);	/* a pad the file lacks is written as 0xFF (read_src) */
	if (at >= lim || len > lim - at) {
		warn("aliupdate: rootfs at 0x%x, 0x%x bytes: past maincode_end (0x%x): refused\n", at, len, lim);
		return -1;
	}
	r->at = at;
	r->len = len;
	return 1;
}

/* the rootfs job of maincode chunk src (of total bytes): queued before the chunk job; 1 queued, 0 none, -1 refused */
static int add_rootfs(struct job *jobs, int *njobs, struct part *p, uint32_t src, uint32_t total, uint32_t span)
{
	struct rootfs r;
	int f = find_rootfs(img_fd, src, img_len, total, span, p->size, &r);

	if (f <= 0)
		return f;
	if (r.at % p->erase || add_job(jobs, njobs, p, src + r.at, r.at, r.len, NULL, 1)) {
		warn("aliupdate: rootfs at 0x%x does not fit the erase blocks of mtd%d: refused\n", r.at, p->idx);
		return -1;
	}
	say("  rootfs squashfs 0x%x bytes (0x%x with pad) -> mtd%d 0x%06x\n", r.used, r.len, p->idx, r.at);
	return 1;
}

/* SPAN of the maincode header now in flash: the loader reaches the next chunk through it */
static int flash_span(uint32_t *span)
{
	char dev[64];
	uint8_t h[16];
	int fd, r;

	fmt_sn(dev, sizeof(dev), MTD_DEV, mainp->idx);
	fd = open(dev, O_RDONLY | O_CLOEXEC);
	r = fd < 0 ? -1 : read_full(fd, h, 0, sizeof(h));
	if (fd >= 0)
		close(fd);
	if (r || be32(h) != MAIN_ID) {
		warn("aliupdate: %s: no maincode header in flash to take the span from: refused\n", dev);
		return -1;
	}
	*span = be32(h + 8);
	return 0;
}

/*
 * The maincode chunk at off of the file, room bytes for it: the loader needs its ID, a CRC that matches and the
 * span to the next chunk it has now.  h: its first 16 bytes, as checked.
 */
static int main_ok(uint32_t off, uint32_t room, uint8_t *h)
{
	uint32_t clen, crc, got, span;

	if (room < HDR || read_full(img_fd, h, off, 16)) {
		warn("  maincode     no chunk header: refused\n");
		return -1;
	}
	clen = be32(h + 4);
	crc = be32(h + 12);
	if (be32(h) != MAIN_ID) {
		warn("  maincode     ID 0x%08x is not a maincode chunk: refused\n", be32(h));
		return -1;
	}
	if (crc == NCRC || clen < HDR - 16 || clen > room - 16) {
		warn("  maincode     %s: refused\n", crc == NCRC ? "no CRC (NCRC)" : "length does not fit");
		return -1;
	}
	if (img_crc(off + 16, clen, &got) || got != crc) {
		warn("  maincode     CRC wrong: refused\n");
		return -1;
	}
	if (flash_span(&span))
		return -1;
	if (be32(h + 8) != span) {
		warn("  maincode     span 0x%x, the header in flash has 0x%x: the chain to the next chunk would break: "
		     "refused\n", be32(h + 8), span);
		return -1;
	}
	return 0;
}

/* ---- what the file is ---- */
/* a chunk header at 0: a printable name and a length that fits the file */
static int chunk_file(void)
{
	uint8_t h[32];
	uint32_t clen;
	int i;

	if (img_len < HDR || read_full(img_fd, h, 0, sizeof(h)))
		return 0;
	clen = be32(h + 4);
	if (!h[16] || clen > img_len)
		return 0;
	for (i = 16; i < 32 && h[i]; i++)
		if (h[i] < 0x20 || h[i] > 0x7E)
			return 0;
	return 1;
}

/* the file covers every partition (a whole flash image)?  1 yes, 0 no, -1 it does but is not as long as the flash */
static int whole_image(void)
{
	uint32_t end = 0;
	int i;

	for (i = 0; i < nparts; i++) {
		if (parts[i].off == 0xFFFFFFFFu || parts[i].off + parts[i].size > img_len)
			return 0;
		if (parts[i].off + parts[i].size > end)
			end = parts[i].off + parts[i].size;
	}
	if (nparts && img_len != end) {
		warn("aliupdate: 0x%x bytes cover every partition, but the flash is 0x%x: not an image of this box, refused\n",
		     img_len, end);
		return -1;
	}
	return nparts > 0;
}

/* the whole chain from 0 to the chunk with span 0: every chunk with a CRC must pass (whole image) */
static int check_chain(void)
{
	uint32_t off = 0, got;
	int i, bad = 0;

	for (i = 0; ; i++) {
		uint8_t h[32];
		uint32_t clen, span, crc;
		char name[17];

		if (i == 64 || img_len - off < HDR || read_full(img_fd, h, off, sizeof(h))) {
			warn("aliupdate: %s at 0x%x: refused\n", i == 64 ? "chunk chain does not end" : "no chunk header", off);
			return -1;
		}
		clen = be32(h + 4);
		span = be32(h + 8);
		crc = be32(h + 12);
		memcpy(name, h + 16, 16);
		name[16] = 0;
		if (crc == NCRC) {
			say("  0x%06x %-12s no CRC to check\n", off, name);
		} else if (clen < HDR - 16 || clen > img_len - off - 16 || (span && span < clen + 16)) {
			warn("  0x%06x %-12s length 0x%x does not fit: refused\n", off, name, clen);
			bad = 1;
		} else if (img_crc(off + 16, clen, &got) || got != crc) {
			warn("  0x%06x %-12s CRC wrong: refused\n", off, name);
			bad = 1;
		} else {
			say("  0x%06x %-12s CRC ok\n", off, name);
		}
		if (!span)
			break;
		if (span < HDR || span > img_len - off - HDR) {
			warn("  0x%06x %-12s span 0x%x leaves the image: chain broken, refused\n", off, name, span);
			return -1;
		}
		off += span;
	}
	return bad ? -1 : 0;
}

/* every read-only partition holds in the image what it holds in this box's flash */
static int same_ro(void)
{
	char dev[64];
	uint32_t o, n;
	int i, fd, bad = 0;

	for (i = 0; i < nparts; i++) {
		struct part *p = &parts[i];

		if (p->writable)
			continue;
		fmt_sn(dev, sizeof(dev), MTD_DEV, p->idx);
		if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0) {
			warn("aliupdate: %s: %s\n", dev, strerror(errno));
			return -1;
		}
		for (o = 0; o < p->size; o += n) {
			n = p->size - o < PIECE ? p->size - o : PIECE;
			if (read_full(fd, piece, o, n) || read_full(img_fd, piece2, p->off + o, n)) {
				warn("aliupdate: %s: read at 0x%x failed\n", dev, o);
				close(fd);
				return -1;
			}
			if (memcmp(piece, piece2, n)) {
				warn("  mtd%d %-12s differs from this box's flash at 0x%x: refused\n", p->idx, p->name, o);
				bad = 1;
				break;
			}
		}
		close(fd);
	}
	return bad ? -1 : 0;
}

/* whole image: each wanted partition gets its range of the image */
static int plan_whole(struct job *jobs, int *njobs)
{
	uint8_t h[16];
	int i, bad = 0;

	say("aliupdate: whole flash image, placed by address\n");
	if (check_chain() || same_ro())
		return -1;
	for (i = 0; i < nparts; i++) {
		struct part *p = &parts[i];

		if (!wanted(p))
			continue;
		if (!p->writable) {
			if (p->selected) {
				warn("  mtd%d %-12s read-only: refused\n", p->idx, p->name);
				bad = 1;
			} else {
				say("  mtd%d %-12s read-only, left alone\n", p->idx, p->name);
			}
			continue;
		}
		if (p == mainp) {			/* the chunk and the rootfs after it only: the jffs2 behind stays */
			int f;

			if (main_ok(p->off, p->size, h)) {
				bad = 1;
				continue;
			}
			f = add_rootfs(jobs, njobs, p, p->off, be32(h + 4) + 16, be32(h + 8));
			if (f < 0 || add_job(jobs, njobs, p, p->off, 0, f ? be32(h + 4) + 16 : p->size, h, 0)) {
				bad = 1;
				continue;
			}
			if (f)
				say("  mtd%d %-12s chunk + rootfs of the image -> partition\n", p->idx, p->name);
			continue;
		}
		if (add_job(jobs, njobs, p, p->off, 0, p->size, NULL, 0)) {
			bad = 1;
			continue;
		}
		say("  mtd%d %-12s 0x%06x..0x%06x of the image -> partition\n", p->idx, p->name, p->off, p->off + p->size);
	}
	return bad ? -1 : 0;
}

/* chunk file: each chunk to the partition of its name */
static int plan_chunks(struct job *jobs, int *njobs)
{
	uint32_t off = 0;
	int bad = 0, i;

	for (i = 0; ; i++) {
		uint8_t h[32], mh[16];
		uint32_t clen, span, crc, total, got;
		char name[17];
		struct part *p;

		if (i == 64 || img_len - off < HDR || read_full(img_fd, h, off, sizeof(h))) {
			warn("aliupdate: %s at 0x%x\n", i == 64 ? "chunk chain does not end" : "no chunk header", off);
			return -1;
		}
		clen = be32(h + 4);
		span = be32(h + 8);
		crc = be32(h + 12);
		memcpy(name, h + 16, 16);
		name[16] = 0;
		total = clen + 16;
		p = find_part(name);
		if (p && !wanted(p)) {
			say("  %-12s not selected, skipped\n", name);
		} else if (!p || !p->writable) {	/* only the chain matters for these (the boot chunk has no LENGTH) */
			if (p && p->selected) {
				warn("  %-12s read-only partition: refused\n", name);
				bad = 1;
			} else {
				say("  %-12s %s, skipped\n", name, p ? "read-only partition" : "no such partition");
			}
		} else if (clen < HDR - 16 || clen > img_len - off - 16 || (span && span < total)) {
			warn("  %-12s at 0x%x: length 0x%x / span 0x%x do not fit the file: refused\n", name, off, clen, span);
			bad = 1;
		} else if (total > p->size) {
			warn("  %-12s 0x%x bytes do not fit mtd%d (0x%x): refused\n", name, total, p->idx, p->size);
			bad = 1;
		} else if (p == mainp) {		/* ID, CRC and span (main_ok says why not) */
			int f = main_ok(off, total, mh) ? -1 : add_rootfs(jobs, njobs, p, off, total, span);

			if (f < 0 || add_job(jobs, njobs, p, off, 0, total, mh, 0))
				bad = 1;
			else
				say("  %-12s 0x%x bytes, CRC ok, span 0x%x as in flash%s -> mtd%d\n", name, total, span,
				    f ? ", rootfs" : "", p->idx);
		} else if (crc != NCRC && (img_crc(off + 16, clen, &got) || got != crc)) {
			warn("  %-12s CRC wrong: refused\n", name);
			bad = 1;
		} else if (add_job(jobs, njobs, p, off, 0, total, crc != NCRC ? h : NULL, 0)) {
			bad = 1;
		} else {
			say("  %-12s 0x%x bytes, %s -> mtd%d\n", name, total,
			    crc == NCRC ? "no CRC (NCRC), not checked" : "CRC ok", p->idx);
		}
		if (!span || span >= img_len - off)	/* last chunk (or the only one, in a chunk file) */
			break;
		if (span < HDR) {
			warn("  %-12s span 0x%x: chain broken, refused\n", name, span);
			return -1;
		}
		off += span;
	}
	return bad ? -1 : 0;
}

/* raw partition image: the PARTITION given, else the file's name, else the only writable partition of that size */
static int plan_raw(const char *file, struct job *jobs, int *njobs)
{
	struct part *p = NULL;
	const char *base = strrchr(file, '/') ? strrchr(file, '/') + 1 : file;
	char stem[32];
	int i, n = 0;

	if (nselected > 1) {
		warn("aliupdate: a raw image (no chunk headers) goes to one partition, not %d\n", nselected);
		return -1;
	}
	for (i = 0; i < nparts; i++)
		if (parts[i].selected)
			p = &parts[i];
	if (!p) {
		fmt_sn(stem, sizeof(stem), "%s", base);
		if (strchr(stem, '.'))
			*strchr(stem, '.') = 0;
		p = find_part(stem);
	}
	if (!p) {
		for (i = 0; i < nparts; i++)
			if (parts[i].writable && parts[i].size == img_len)
				p = &parts[i], n++;
		if (n != 1)
			p = NULL;
	}
	if (!p) {
		warn("aliupdate: %s: no chunk headers and no partition found for it; name one\n", base);
		return -1;
	}
	/*
	 * A maincode chunk is recognised as a chunk file and never gets here; anything else in maincode leaves the
	 * box unbootable until a UART recovery.
	 */
	if (p == mainp) {
		warn("aliupdate: %s: not a maincode chunk image (maincode.abs): refused\n", base);
		return -1;
	}
	if (!p->writable || img_len > p->size) {
		warn("aliupdate: %s: %s\n", p->name, !p->writable ? "read-only partition" : "image larger than the partition");
		return -1;
	}
	if (add_job(jobs, njobs, p, 0, 0, img_len, NULL, 0))
		return -1;
	say("  raw image 0x%x bytes -> mtd%d (%s)\n", img_len, p->idx, p->name);
	return 0;
}

/* ---- writing ---- */
static int erase_block(int fd, uint32_t off, uint32_t n)
{
#ifdef ALIUPDATE_HOST_TEST			/* a file has no MEMERASE: the test fills 0xFF instead */
	memset(piece2, 0xFF, n);
	return write_full(fd, piece2, off, n);
#else
	struct erase_info_user e = { off, n };

	return ioctl(fd, MEMERASE, &e);
#endif
}

/* partition offset past the rootfs that is on flash now (the start of rootfs_data), or at when there is none */
static uint32_t rootfs_end(int fd, uint32_t at, uint32_t psize)
{
	uint8_t h[64];
	uint32_t used;

	if (read_full(fd, h, at, sizeof(h)) || memcmp(h, "hsqs", 4))
		return at;
	used = le32(h + 40);
	if (le32(h + 44) || used < 96 || used > psize - at)
		return at;
	return at + ((used + PIECE - 1) & ~(PIECE - 1));
}

/* the erase block at o of the job as it should be: the flash's bytes (cur) with the job's bytes of the file over them */
static int fill(const struct job *j, int fd, uint32_t o, uint8_t *want, uint8_t *cur)
{
	uint32_t n = j->len - o < j->p->erase ? j->len - o : j->p->erase;

	if (read_full(fd, cur, j->at + o, j->p->erase) || read_src(j->off + o, want, n))
		return -1;
	memcpy(want + n, cur + n, j->p->erase - n);	/* past the end of a chunk the flash keeps what it holds */
	return 0;
}

/* writes want over the erase block at partition offset a unless it is there already (cur), and reads it back */
static int put(int fd, const char *dev, uint32_t a, const uint8_t *want, uint8_t *cur, uint32_t blk, uint32_t *changed)
{
	if (!memcmp(cur, want, blk))
		return 0;			/* already there: no erase, no write */
	(*changed)++;
	touched++;
	if (erase_block(fd, a, blk) || write_full(fd, want, a, blk)) {
		warn("aliupdate: %s: erase/write at 0x%x failed: %s\n", dev, a, strerror(errno));
		return -1;
	}
	if (read_full(fd, cur, a, blk) || memcmp(cur, want, blk)) {
		warn("aliupdate: %s: verify at 0x%x failed\n", dev, a);
		return -1;
	}
	return 0;
}

/*
 * rootfs_data: the jffs2 with the configuration, from the end of the squashfs to the end of the partition
 * (maincode_end).  A write of the rootfs empties it; with -p it is kept.  jffs2 finds its nodes by a scan and does not
 * care where an erase block lies or about blank ones in front, so its start may move:
 *   shorter squashfs: what is left of the old one is erased, the jffs2 stays where it is;
 *   longer squashfs: the jffs2 blocks it will cover are first copied to free blocks further on; not enough of them:
 *   refused before anything is written.
 */
enum { B_BLANK, B_MARKER, B_JFFS2, B_OTHER };	/* all 0xFF; only a cleanmarker; jffs2 with content; anything else */

static int block_kind(int fd, uint32_t a, uint8_t *buf, uint32_t blk)
{
	uint32_t k, from = 0;

	if (read_full(fd, buf, a, blk)) {
		warn("aliupdate: rootfs_data: read at 0x%x failed\n", a);
		return -1;
	}
	if (buf[0] == 0x85 && buf[1] == 0x19 && buf[2] == 0x03 && buf[3] == 0x20 && le32(buf + 4) == 12)
		from = 12;
	for (k = from; k < blk && buf[k] == 0xFF; k++)
		;
	if (k == blk)
		return from ? B_MARKER : B_BLANK;
	return buf[0] == 0x85 && buf[1] == 0x19 ? B_JFFS2 : B_OTHER;
}

/* -p with a longer squashfs (rootfs_data began at old): the blocks in its way go to free ones behind it.  doit 0: only
 * see whether they fit.  -1: they do not, or an error */
static int move_data(int fd, const char *dev, const struct job *j, uint32_t old, int doit)
{
	uint32_t blk = j->p->erase, end = j->at + j->len, to = end, a, n = 0, dummy = 0;
	uint8_t *buf = bufs[1], *cur = bufs[2];
	int k, r = -1;

	for (a = old; a < end; a += blk) {
		if ((k = block_kind(fd, a, buf, blk)) < 0)
			goto out;
		if (k != B_JFFS2)
			continue;
		for (; to + blk <= j->p->size; to += blk) {
			if ((k = block_kind(fd, to, cur, blk)) < 0)
				goto out;
			if (k == B_BLANK || k == B_MARKER)
				break;
		}
		if (to + blk > j->p->size) {
			warn("aliupdate: -p: the new rootfs is longer and the configuration (rootfs_data) does not fit behind it\n");
			goto out;
		}
		if (doit && put(fd, dev, to, buf, cur, blk, &dummy))
			goto out;
		to += blk;
		n++;
	}
	if (n)
		say("aliupdate: %s: %u rootfs_data blocks %s behind the longer rootfs\n", dev, n, doit ? "moved" : "to be moved");
	r = 0;
out:
	return r;
}

/* after the squashfs is written: everything behind it is erased (blank blocks are skipped); with -p only up to the first
 * jffs2 block.  old: where rootfs_data began before (what lies in front of it is the old squashfs) */
static int clear_data(int fd, const char *dev, const struct job *j, uint32_t old, uint8_t *buf)
{
	uint32_t blk = j->p->erase, a = j->at + j->len, to = j->p->size, n = 0, b;
	int k;

	if (keep)
		for (b = old > a ? old : a; b + blk <= j->p->size; b += blk) {
			if ((k = block_kind(fd, b, buf, blk)) < 0)
				return -1;
			if (k == B_JFFS2 || k == B_MARKER) {
				to = b;
				break;
			}
		}
	for (; a + blk <= to; a += blk) {
		if ((k = block_kind(fd, a, buf, blk)) < 0)
			return -1;
		if (k == B_BLANK || (k == B_MARKER && !keep))
			continue;		/* no configuration in it */
		touched++;
		if (erase_block(fd, a, blk)) {
			warn("aliupdate: %s: erase at 0x%x failed: %s\n", dev, a, strerror(errno));
			return -1;
		}
		n++;
	}
	if (to < j->p->size)
		say("aliupdate: %s: configuration (rootfs_data) kept, from 0x%x\n", dev, to);
	else
		say("aliupdate: %s: rootfs_data empty, %u blocks erased%s\n", dev, n, keep ? " (there was no configuration)" : "");
	return 0;
}

/* The running system's jffs2 must not write into flash that changes under it: read-only first (this also writes out what
 * it still holds).  back: read-write again, nothing was changed after all */
static void freeze_data(int back)
{
#ifndef HOST_TEST
	if (mount("mtd:rootfs_data", "/overlay", "jffs2", MS_REMOUNT | (back ? 0 : MS_RDONLY), NULL) && !back &&
	    errno != EINVAL && errno != ENOENT)
		warn("aliupdate: /overlay stays writable (%s)\n", strerror(errno));
#else
	(void)back;
#endif
}

/*
 * One job, erase block by erase block: identical blocks are skipped, changed ones erased, written, read back.
 * The first block (the chunk header) is read first, so that the CRC runs over the bytes in order, and written last,
 * once the CRC over exactly the bytes written matches the one checked: the file is read again here, and a header
 * must never be written over a chunk that differs from what was checked.
 */
static int write_part(const struct job *j)
{
	char dev[64];
	uint32_t blk = j->p->erase, o, n, a, b, end = 0, changed = 0, crc = 0xFFFFFFFFu;
	uint32_t cend = j->crc ? 16 + be32(j->hdr + 4) : 0;	/* the CRC covers 16..cend of the job */
	uint8_t *head = bufs[0], *want = bufs[1], *cur = bufs[2], *buf;
	int fd;

	fmt_sn(dev, sizeof(dev), MTD_DEV, j->p->idx);
	fd = open(dev, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		warn("aliupdate: %s: %s\n", dev, strerror(errno));
		goto fail;
	}
	if (j->rfs) {
		freeze_data(0);
		end = rootfs_end(fd, j->at, j->p->size);
		if (keep && end > j->at && end < j->at + j->len && move_data(fd, dev, j, end, 1))
			goto fail;
	}
	for (o = 0; o < j->len; o += blk) {
		buf = o ? want : head;
		if (fill(j, fd, o, buf, cur)) {
			warn("aliupdate: %s: read at 0x%x failed\n", dev, j->at + o);
			goto fail;
		}
		n = j->len - o < blk ? j->len - o : blk;
		a = o < 16 ? 16 : o;
		b = o + n < cend ? o + n : cend;
		if (a < b)
			crc = crc_mpeg2(crc, buf + (a - o), b - a);
		if (o && put(fd, dev, j->at + o, want, cur, blk, &changed))
			goto fail;
	}
	if (j->crc && (crc != be32(j->hdr + 12) || memcmp(head, j->hdr, 16))) {
		warn("aliupdate: %s: the file changed since it was checked (CRC 0x%08x): header not written\n", dev, crc);
		goto fail;
	}
	if (read_full(fd, cur, j->at, blk) || put(fd, dev, j->at, head, cur, blk, &changed))
		goto fail;
	say("aliupdate: %s (%s): %u of %u blocks written, verified%s\n", dev, j->rfs ? "rootfs" : j->p->name, changed,
	    (j->len + blk - 1) / blk, j->crc ? ", CRC ok" : "");
	if (j->rfs && clear_data(fd, dev, j, end, cur))
		goto fail;
	close(fd);
	return 0;
fail:
	if (fd >= 0)
		close(fd);
	return -1;
}

/* -p, before anything is written: will the configuration fit? */
static int check_move(const struct job *j)
{
	char dev[64];
	uint32_t old;
	int fd, r = 0;

	fmt_sn(dev, sizeof(dev), MTD_DEV, j->p->idx);
	fd = open(dev, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		warn("aliupdate: %s: %s\n", dev, strerror(errno));
		return -1;
	}
	old = rootfs_end(fd, j->at, j->p->size);
	if (old > j->at && old < j->at + j->len)
		r = move_data(fd, dev, j, old, 0);
	close(fd);
	return r;
}

/* -d.  On a file system mounted read-only: read-write for the moment (its mount point: up from the file's directory until
 * the device changes) */
static void delete_file(const char *file)
{
	char mp[PATH_MAX];
	const char *slash = strrchr(file, '/');
	size_t n = slash ? (size_t)(slash - file) + 1 : 2;
	struct stat a, b;
	int e, ro = 0;

	close(img_fd);			/* an open deleted file would keep the disk from going back to read-only */
	img_fd = -1;
	e = unlink(file) ? errno : 0;
	if (e == EROFS && n + 4 < sizeof(mp)) {
		memcpy(mp, slash ? file : "./", n);
		mp[n] = 0;
		while (n + 4 < sizeof(mp) && !stat(mp, &a)) {
			strcpy(mp + n, "../");
			if (stat(mp, &b) || a.st_dev != b.st_dev || a.st_ino == b.st_ino) {
				mp[n] = 0;
				break;
			}
			n += 3;
		}
		ro = !mount("none", mp, NULL, MS_REMOUNT | MS_NOATIME | MS_NODIRATIME, NULL);
		if (ro)
			e = unlink(file) ? errno : 0;
	}
	sync();
	if (ro)
		mount("none", mp, NULL, MS_REMOUNT | MS_RDONLY | MS_NOATIME | MS_NODIRATIME, NULL);
	if (e)
		warn("aliupdate: %s NOT deleted: %s\n", file, strerror(e));
	else
		say("aliupdate: %s deleted\n", file);
}

/* initd stops the programs, unmounts the disks and restarts; if it does not answer, without it */
static void restart(void)
{
#ifndef HOST_TEST
	sync();
	signal(SIGTERM, SIG_DFL);		/* everything is written: initd may end us now (diskd reads that) */
	if (kill(1, SIGTERM) == 0)
		sleep(60);			/* (initd ends this program, too) */
	sync();
	reboot(RB_AUTOBOOT);
#endif
}

static int update(const char *file, int dry)
{
	struct job jobs[MAX_JOBS];
	struct stat s;
	int njobs = 0, i, r = 0;

	img_fd = open(file, O_RDONLY | O_CLOEXEC);
	if (img_fd < 0 || fstat(img_fd, &s) || s.st_size <= 0 || s.st_size > 64 << 20) {
		warn("aliupdate: %s: %s\n", file, img_fd < 0 ? strerror(errno) : "empty or too large");
		return 1;
	}
	img_len = (uint32_t)s.st_size;
	say("aliupdate: %s, %u bytes\n", file, img_len);
	if (chunk_file())
		r = (i = whole_image()) < 0 ? -1 : i ? plan_whole(jobs, &njobs) : plan_chunks(jobs, &njobs);
	else
		r = plan_raw(file, jobs, &njobs);
	for (i = 0; !r && i < nparts; i++)
		if (parts[i].selected && !parts[i].planned) {
			warn("aliupdate: %s is not in %s\n", parts[i].name, file);
			r = -1;
		}
	if (r) {
		warn("aliupdate: refused, nothing written\n");
		return 1;
	}
	if (!njobs) {
		say("aliupdate: nothing to write\n");
		return 0;
	}
	if (take_bufs(jobs, njobs)) {
		warn("aliupdate: out of memory, nothing written\n");
		return 1;
	}
	for (i = 0; keep && i < njobs && !r; i++)
		if (jobs[i].rfs)
			r = check_move(&jobs[i]);
	if (r) {
		warn("aliupdate: refused, nothing written\n");
		return 1;
	}
	if (dry) {
		say("aliupdate: check only (-c), nothing written\n");
		return 0;
	}
	/* a restart asked for by somebody else, or the reader of our messages going away, must not end this half way */
	signal(SIGTERM, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	signal(SIGINT, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);
	for (i = 0; i < njobs && !r; i++)
		r = write_part(&jobs[i]);
	if (r) {
		warn("aliupdate: FAILED - do not reboot before writing a good image again\n");
		return 1;
	}
	if (!touched) {
		freeze_data(1);
		say("aliupdate: done, the flash held all of it already\n");
		if (del)
			delete_file(file);
		return 0;
	}
	if (del)
		delete_file(file);
	say("aliupdate: done, restarting\n");
	restart();
	return 0;
}

/* ---- backup ---- */
/* length of a backup of p: maincode with a rootfs is its chunk, 0xFF pad and rootfs (no jffs2 after it); else all */
static int dump_len(const struct part *p, uint32_t *n)
{
	char dev[64];
	uint8_t h[32];
	struct rootfs r;
	uint32_t total, span;
	int fd, f;

	*n = p->size;
	if (strcasecmp(p->name, "maincode"))
		return 0;
	fmt_sn(dev, sizeof(dev), MTD_DEV, p->idx);
	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0) {
		warn("aliupdate: %s: %s\n", dev, strerror(errno));
		return -1;
	}
	if (read_full(fd, h, 0, sizeof(h)) || be32(h) != MAIN_ID || be32(h + 4) < HDR - 16 ||
	    be32(h + 4) + 16 > p->size) {
		close(fd);
		return 0;			/* not a maincode chunk: the whole partition, as before */
	}
	total = be32(h + 4) + 16;
	span = be32(h + 8);
	f = find_rootfs(fd, 0, p->size, total, span, p->size, &r);
	close(fd);
	if (f < 0)
		return -1;
	if (f)
		*n = r.at + r.len;
	return 0;
}

/* copies the first size bytes of partition p into out at offset at, then reads both back and compares;
 * crc: of what was written */
static int copy_part(const struct part *p, int out, uint32_t at, uint32_t *crc, uint32_t size)
{
	char dev[64];
	uint32_t o;
	int fd;

	fmt_sn(dev, sizeof(dev), MTD_DEV, p->idx);
	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0) {
		warn("aliupdate: %s: %s\n", dev, strerror(errno));
		return -1;
	}
	for (o = 0; o < size; o += PIECE) {
		uint32_t n = size - o < PIECE ? size - o : PIECE;

		if (read_full(fd, piece, o, n) || write_full(out, piece, at + o, n)) {
			warn("aliupdate: %s: copy at 0x%x failed: %s\n", dev, o, strerror(errno));
			close(fd);
			return -1;
		}
		*crc = crc_mpeg2(*crc, piece, n);
	}
	if (fsync(out)) {
		warn("aliupdate: sync failed: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	for (o = 0; o < size; o += PIECE) {	/* read back */
		uint32_t n = size - o < PIECE ? size - o : PIECE;

		if (read_full(fd, piece, o, n) || read_full(out, piece2, at + o, n) || memcmp(piece, piece2, n)) {
			warn("aliupdate: %s: backup differs from the flash at 0x%x\n", dev, o);
			close(fd);
			return -1;
		}
	}
	close(fd);
	return 0;
}

static int create_new(const char *path)
{
	int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);

	if (fd < 0)
		warn("aliupdate: %s: %s\n", path, errno == EEXIST ? "exists, not overwritten" : strerror(errno));
	return fd;
}

static int backup(const char *out)
{
	uint32_t crc = 0xFFFFFFFFu, end = 0, at, n;
	int i, fd;

	if (nselected) {			/* the named partitions, one file each in the directory out */
		if (mkdir(out, 0755) && errno != EEXIST) {
			warn("aliupdate: %s: %s\n", out, strerror(errno));
			return 1;
		}
		for (i = 0; i < nparts; i++) {
			char path[256];

			if (!parts[i].selected)
				continue;
			fmt_sn(path, sizeof(path), "%s/%s.bin", out, parts[i].name);
			crc = 0xFFFFFFFFu;
			if (dump_len(&parts[i], &n))
				return 1;
			if ((fd = create_new(path)) < 0)
				return 1;
			if (copy_part(&parts[i], fd, 0, &crc, n)) {
				close(fd);
				return 1;
			}
			close(fd);
			say("aliupdate: mtd%d %-12s -> %s (0x%x bytes, CRC 0x%08x), verified\n", parts[i].idx, parts[i].name,
			    path, n, crc);
		}
		return 0;
	}
	/* the whole flash: every partition at its address, 0xFF between them */
	for (i = 0; i < nparts; i++) {
		if (parts[i].off == 0xFFFFFFFFu) {
			warn("aliupdate: no offset for mtd%d (old kernel?): name the partitions to back up\n", parts[i].idx);
			return 1;
		}
		if (parts[i].off + parts[i].size > end)
			end = parts[i].off + parts[i].size;
	}
	if ((fd = create_new(out)) < 0)
		return 1;
	memset(piece, 0xFF, PIECE);
	for (at = 0; at < end; at += PIECE)
		if (write_full(fd, piece, at, end - at < PIECE ? end - at : PIECE)) {
			warn("aliupdate: %s: %s\n", out, strerror(errno));
			close(fd);
			return 1;
		}
	for (i = 0; i < nparts; i++) {
		if (copy_part(&parts[i], fd, parts[i].off, &crc, parts[i].size)) {
			close(fd);
			return 1;
		}
		say("  mtd%d %-12s 0x%06x..0x%06x\n", parts[i].idx, parts[i].name, parts[i].off, parts[i].off + parts[i].size);
	}
	close(fd);
	say("aliupdate: whole flash -> %s (0x%x bytes), verified\n", out, end);
	return 0;
}

int main(int argc, char **argv)
{
	char *names[MAX_PART];
	const char *file = NULL;
	int dry = 0, save = 0, nnames = 0, i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-c"))
			dry = 1;
		else if (!strcmp(argv[i], "-p"))
			keep = 1;
		else if (!strcmp(argv[i], "-d"))
			del = 1;
		else if (!strcmp(argv[i], "-w"))
			save = 1;
		else if (argv[i][0] == '-')
			file = NULL, i = argc, nnames = -1;
		else if (!file)
			file = argv[i];
		else if (nnames < MAX_PART)
			names[nnames++] = argv[i];
	}
	if (!file || nnames < 0 || (save && (dry || keep || del)) || (dry && del)) {
		/* (warn's line buffer is short: one call a line) */
		static const char *const usage[] = {
			"usage: aliupdate [-c] [-p] [-d] FILE [PARTITION...]",
			"         write FILE (what goes where is read from the file; a maincode chunk brings its rootfs along)",
			"         and restart; the configuration is erased",
			"           -p  keep the configuration (rootfs_data)",
			"           -d  delete FILE once the flash holds it",
			"           -c  check only, write nothing",
			"       aliupdate -w OUTPUT [PARTITION...]",
			"         back up the whole flash to OUTPUT, or the named partitions to OUTPUT/<name>.bin",
			"         (maincode: chunk + rootfs when there is one, no jffs2 after it)",
		};

		for (i = 0; i < (int)(sizeof(usage) / sizeof(usage[0])); i++)
			warn("%s\n", usage[i]);
		return 2;
	}
	if (load_parts() || select_parts(names, nnames))
		return 1;
	mainp = find_part("maincode");
	return save ? backup(file) : update(file, dry);
}
