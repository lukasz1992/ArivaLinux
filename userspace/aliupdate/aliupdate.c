/*
 * aliupdate: writes and backs up the flash of an ALi C3503D box from Linux, through its MTD partitions.
 *
 *   aliupdate [-n] [-r] FILE [PARTITION...]     write FILE (a local file: USB stick, copied over telnet, ...)
 *   aliupdate -w OUTPUT [PARTITION...]          back up: no PARTITION = the whole flash as one image file OUTPUT;
 *                                               with PARTITIONs, OUTPUT is a directory and each goes to <name>.bin
 *     -n  check only, write nothing             -r  reboot after a successful write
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
 * is written unless all passed.  Each partition is then written erase block by erase block: a block that already
 * holds the same bytes is neither erased nor written; a changed one is erased, written and read back; bytes of the
 * last block past the end of a chunk keep what the flash held.  The block with the chunk header goes last, and only
 * if the CRC of the bytes just written (not of an earlier read of the file) matches: an interrupted or failed write
 * leaves the old header, whose CRC no longer matches, never a new header over a partly written chunk.  Files are read
 * and written in pieces: on this no-MMU box an 8 MB image does not fit one contiguous allocation.  A backup never
 * overwrites an existing file, holds 0xFF in the gaps between partitions, and is read back and compared with the flash.
 * Exit status: 0 done (or nothing to do), 1 refused or failed, 2 usage.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
#include <mtd/mtd-user.h>
#include "out.h"

#define HDR		128
#define NCRC		0x4E435243u
#define MAIN_ID		0x01FE0101u
#define MAX_PART	16
#define PIECE		0x10000

struct part {
	int idx;
	char name[32];
	uint32_t off, size, erase;
	int writable, selected, planned;
};

struct job {
	struct part *p;
	uint32_t off, len;		/* in the file */
	int crc;			/* a chunk with a CRC starts at off: its CRC is checked again on the bytes written */
	uint8_t hdr[16];		/* ID, LENGTH, SPAN, CRC of that chunk, as checked */
};

static struct part parts[MAX_PART], *mainp;
static int nparts, nselected;
static int img_fd = -1;
static uint32_t img_len;
static uint8_t piece[PIECE], piece2[PIECE];

static uint32_t be32(const uint8_t *b) { return (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3]; }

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

/* hdr: the first 16 bytes of a chunk with a CRC at off, NULL for none */
static int add_job(struct job *jobs, int *n, struct part *p, uint32_t off, uint32_t len, const uint8_t *hdr)
{
	struct job *j = &jobs[*n];

	/* written erase block by erase block: a partition that does not end on a block boundary cannot be */
	if (*n >= MAX_PART || p->planned || off > img_len || len > img_len - off || len > p->size || p->size % p->erase) {
		warn("aliupdate: mtd%d %s: 0x%x bytes at 0x%x cannot be written there: refused\n", p->idx, p->name, len, off);
		return -1;
	}
	j->p = p;
	j->off = off;
	j->len = len;
	j->crc = hdr != NULL;
	if (hdr)
		memcpy(j->hdr, hdr, 16);
	p->planned = 1;
	(*n)++;
	return 0;
}

/* SPAN of the maincode header now in flash: the loader reaches the next chunk through it */
static int flash_span(uint32_t *span)
{
	char dev[24];
	uint8_t h[16];
	int fd, r;

	fmt_sn(dev, sizeof(dev), "/dev/mtd%d", mainp->idx);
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
	char dev[24];
	uint32_t o, n;
	int i, fd, bad = 0;

	for (i = 0; i < nparts; i++) {
		struct part *p = &parts[i];

		if (p->writable)
			continue;
		fmt_sn(dev, sizeof(dev), "/dev/mtd%d", p->idx);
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
		if (p == mainp && main_ok(p->off, p->size, h)) {
			bad = 1;
			continue;
		}
		if (add_job(jobs, njobs, p, p->off, p->size, p == mainp ? h : NULL)) {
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
			if (main_ok(off, total, mh) || add_job(jobs, njobs, p, off, total, mh))
				bad = 1;
			else
				say("  %-12s 0x%x bytes, CRC ok, span 0x%x as in flash -> mtd%d\n", name, total, span, p->idx);
		} else if (crc != NCRC && (img_crc(off + 16, clen, &got) || got != crc)) {
			warn("  %-12s CRC wrong: refused\n", name);
			bad = 1;
		} else if (add_job(jobs, njobs, p, off, total, crc != NCRC ? h : NULL)) {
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
	if (add_job(jobs, njobs, p, 0, img_len, NULL))
		return -1;
	say("  raw image 0x%x bytes -> mtd%d (%s)\n", img_len, p->idx, p->name);
	return 0;
}

/* ---- writing ---- */
/* the erase block at o as it should be: the flash's bytes (cur) with the job's bytes of the file over them */
static int fill(const struct job *j, int fd, uint32_t o, uint8_t *want, uint8_t *cur)
{
	uint32_t n = j->len - o < j->p->erase ? j->len - o : j->p->erase;

	if (read_full(fd, cur, o, j->p->erase) || read_full(img_fd, want, j->off + o, n))
		return -1;
	memcpy(want + n, cur + n, j->p->erase - n);	/* past the end of a chunk the flash keeps what it holds */
	return 0;
}

/* writes want over the erase block at o unless it is there already (cur), and reads it back */
static int put(int fd, const char *dev, uint32_t o, const uint8_t *want, uint8_t *cur, uint32_t blk, uint32_t *changed)
{
	struct erase_info_user e = { o, blk };

	if (!memcmp(cur, want, blk))
		return 0;			/* already there: no erase, no write */
	(*changed)++;
	if (ioctl(fd, MEMERASE, &e) || write_full(fd, want, o, blk)) {
		warn("aliupdate: %s: erase/write at 0x%x failed: %s\n", dev, o, strerror(errno));
		return -1;
	}
	if (read_full(fd, cur, o, blk) || memcmp(cur, want, blk)) {
		warn("aliupdate: %s: verify at 0x%x failed\n", dev, o);
		return -1;
	}
	return 0;
}

/*
 * One partition, erase block by erase block: identical blocks are skipped, changed ones erased, written, read back.
 * The first block (the chunk header) is read first, so that the CRC runs over the bytes in order, and written last,
 * once the CRC over exactly the bytes written matches the one checked: the file is read again here, and a header
 * must never be written over a chunk that differs from what was checked.
 */
static int write_part(const struct job *j)
{
	char dev[24];
	uint32_t blk = j->p->erase, o, n, a, b, changed = 0, crc = 0xFFFFFFFFu;
	uint32_t cend = j->crc ? 16 + be32(j->hdr + 4) : 0;	/* the CRC covers 16..cend of the job */
	uint8_t *head = malloc(blk), *want = malloc(blk), *cur = malloc(blk), *buf;
	int fd;

	fmt_sn(dev, sizeof(dev), "/dev/mtd%d", j->p->idx);
	fd = open(dev, O_RDWR | O_CLOEXEC);
	if (fd < 0 || !head || !want || !cur) {
		warn("aliupdate: %s: %s\n", dev, fd < 0 ? strerror(errno) : "out of memory");
		goto fail;
	}
	for (o = 0; o < j->len; o += blk) {
		buf = o ? want : head;
		if (fill(j, fd, o, buf, cur)) {
			warn("aliupdate: %s: read at 0x%x failed\n", dev, o);
			goto fail;
		}
		n = j->len - o < blk ? j->len - o : blk;
		a = o < 16 ? 16 : o;
		b = o + n < cend ? o + n : cend;
		if (a < b)
			crc = crc_mpeg2(crc, buf + (a - o), b - a);
		if (o && put(fd, dev, o, want, cur, blk, &changed))
			goto fail;
	}
	if (j->crc && (crc != be32(j->hdr + 12) || memcmp(head, j->hdr, 16))) {
		warn("aliupdate: %s: the file changed since it was checked (CRC 0x%08x): header not written\n", dev, crc);
		goto fail;
	}
	if (read_full(fd, cur, 0, blk) || put(fd, dev, 0, head, cur, blk, &changed))
		goto fail;
	say("aliupdate: %s (%s): %u of %u blocks written, verified%s\n", dev, j->p->name, changed,
	    (j->len + blk - 1) / blk, j->crc ? ", CRC ok" : "");
	free(head);
	free(want);
	free(cur);
	close(fd);
	return 0;
fail:
	free(head);
	free(want);
	free(cur);
	if (fd >= 0)
		close(fd);
	return -1;
}

static int update(const char *file, int dry, int boot)
{
	struct job jobs[MAX_PART];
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
	if (dry) {
		say("aliupdate: check only (-n), nothing written\n");
		return 0;
	}
	for (i = 0; i < njobs && !r; i++)
		r = write_part(&jobs[i]);
	if (r) {
		warn("aliupdate: FAILED - do not reboot before writing a good image again\n");
		return 1;
	}
	say("aliupdate: done%s\n", boot ? ", rebooting" : "; reboot to start the new image");
	if (boot) {
		sync();
		reboot(RB_AUTOBOOT);
	}
	return 0;
}

/* ---- backup ---- */
/* copies partition p into out at offset at, then reads both back and compares; crc: of what was written */
static int copy_part(const struct part *p, int out, uint32_t at, uint32_t *crc)
{
	char dev[24];
	uint32_t o;
	int fd;

	fmt_sn(dev, sizeof(dev), "/dev/mtd%d", p->idx);
	if ((fd = open(dev, O_RDONLY | O_CLOEXEC)) < 0) {
		warn("aliupdate: %s: %s\n", dev, strerror(errno));
		return -1;
	}
	for (o = 0; o < p->size; o += PIECE) {
		uint32_t n = p->size - o < PIECE ? p->size - o : PIECE;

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
	for (o = 0; o < p->size; o += PIECE) {	/* read back */
		uint32_t n = p->size - o < PIECE ? p->size - o : PIECE;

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
	uint32_t crc = 0xFFFFFFFFu, end = 0, at;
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
			if ((fd = create_new(path)) < 0)
				return 1;
			if (copy_part(&parts[i], fd, 0, &crc)) {
				close(fd);
				return 1;
			}
			close(fd);
			say("aliupdate: mtd%d %-12s -> %s (0x%x bytes, CRC 0x%08x), verified\n", parts[i].idx, parts[i].name,
			    path, parts[i].size, crc);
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
		if (copy_part(&parts[i], fd, parts[i].off, &crc)) {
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
	int dry = 0, boot = 0, save = 0, nnames = 0, i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-n"))
			dry = 1;
		else if (!strcmp(argv[i], "-r"))
			boot = 1;
		else if (!strcmp(argv[i], "-w"))
			save = 1;
		else if (argv[i][0] == '-')
			file = NULL, i = argc, nnames = -1;
		else if (!file)
			file = argv[i];
		else if (nnames < MAX_PART)
			names[nnames++] = argv[i];
	}
	if (!file || nnames < 0 || (save && (dry || boot))) {
		warn("usage: aliupdate [-n] [-r] FILE [PARTITION...]   write FILE (what goes where is read from the file)\n"
		     "       aliupdate -w OUTPUT [PARTITION...]        back up the whole flash to OUTPUT, or the named\n"
		     "                                                 partitions to OUTPUT/<name>.bin\n");
		return 2;
	}
	if (load_parts() || select_parts(names, nnames))
		return 1;
	mainp = find_part("maincode");
	return save ? backup(file) : update(file, dry, boot);
}
