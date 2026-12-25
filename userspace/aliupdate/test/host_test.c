/*
 * host test of aliupdate's rootfs (squashfs after the maincode chunk): the real code from ../aliupdate.c, built with the
 * host cc, runs against a file as the maincode partition (MTD_DEV) and synthetic images from gen_fixture.py.
 * Run it with run_host_test.sh (builds, makes the fixtures, prints the result).
 *
 *   host_test FIXTURE_DIR
 */
#include <stdio.h>
#include <stdlib.h>

#define main aliupdate_main
#define HOST_TEST
#define ALIUPDATE_HOST_TEST 1
#define MTD_DEV "/tmp/aliupdate-host/mtd%d.bin"
#include "../aliupdate.c"
#undef main

#define DEV_PATH	"/tmp/aliupdate-host/mtd3.bin"
#define DUMP_PATH	"/tmp/aliupdate-host/dump.abs"
#define PSIZE		0x460000u		/* maincode partition of the box: 0x130000..0x590000 */
#define POFF		0x130000u		/* its flash offset (whole image test) */
#define ROOT_AT		0x40000u		/* squashfs offset in the partition (chunk 200128 bytes) */

static const char *fx;
static int fails, passes;

#define CHECK(c, what) do { \
	if (c) { passes++; } else { fails++; printf("FAIL line %d: %s\n", __LINE__, what); } \
} while (0)

static uint8_t *load(const char *path, uint32_t *n)
{
	FILE *f = fopen(path, "rb");
	uint8_t *b;

	if (!f) {
		printf("cannot open %s\n", path);
		exit(2);
	}
	fseek(f, 0, SEEK_END);
	*n = (uint32_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	b = malloc(*n ? *n : 1);
	if (fread(b, 1, *n, f) != *n)
		exit(2);
	fclose(f);
	return b;
}

/* path of a fixture; a small ring so several can be used in one call */
static const char *fxp(const char *name)
{
	static char ring[8][256];
	static int i;
	char *p = ring[i++ & 7];

	snprintf(p, 256, "%s/%s", fx, name);
	return p;
}

static uint8_t *fixture(const char *name, uint32_t *n) { return load(fxp(name), n); }

/* the fake flash: 0xA5 (stands in for rootfs_data) everywhere, then the given fixture at 0 */
static void make_dev(const char *from)
{
	uint8_t *b = malloc(PSIZE);
	uint32_t n = 0;
	FILE *f;

	memset(b, 0xA5, PSIZE);
	if (from) {
		uint8_t *s = fixture(from, &n);

		memcpy(b, s, n);
		free(s);
	}
	f = fopen(DEV_PATH, "wb");
	if (!f || fwrite(b, 1, PSIZE, f) != PSIZE)
		exit(2);
	fclose(f);
	free(b);
}

static void reset(uint32_t off, uint32_t size)
{
	memset(parts, 0, sizeof(parts));
	parts[0].idx = 3;
	strcpy(parts[0].name, "maincode");
	parts[0].off = off;
	parts[0].size = size;
	parts[0].erase = PIECE;
	parts[0].writable = 1;
	nparts = 1;
	nselected = 0;
	mainp = &parts[0];
}

/* the planner alone on a chunk file */
static int plan_file(const char *name, struct job *jobs, int *n)
{
	struct stat s;

	img_fd = open(fxp(name), O_RDONLY);
	fstat(img_fd, &s);
	img_len = (uint32_t)s.st_size;
	*n = 0;
	return plan_chunks(jobs, n);
}

static uint32_t roundup(uint32_t v) { return (v + PIECE - 1) & ~(PIECE - 1); }

/* dev[at..at+len) holds the first srcn bytes of src, then 0xFF (the pad) */
static int same_rootfs(const uint8_t *dev, const uint8_t *src, uint32_t srcn, uint32_t len)
{
	uint32_t i;

	for (i = 0; i < len; i++)
		if (dev[i] != (i < srcn ? src[i] : 0xFF))
			return 0;
	return 1;
}

static int same(const uint8_t *a, const uint8_t *b, uint32_t off, uint32_t n) { return !memcmp(a + off, b + off, n); }

int main(int argc, char **argv)
{
	struct job jobs[MAX_JOBS];
	uint8_t *dev, *oldf, *newf, *shortf, *nosq, *img, *snap;
	uint32_t oldn, newn, shortn, dn, total, used, len, oldlen, crc = 0xFFFFFFFFu, n;
	int nj, fd;

	if (argc != 2) {
		printf("usage: host_test FIXTURE_DIR\n");
		return 2;
	}
	fx = argv[1];
	oldf = fixture("old.abs", &oldn);
	newf = fixture("new.abs", &newn);
	shortf = fixture("short.abs", &shortn);
	nosq = fixture("nosq.abs", &n);
	img = fixture("image.bin", &n);

	total = be32(newf + 4) + 16;
	used = le32(newf + ROOT_AT + 40);
	len = roundup(used);
	oldlen = roundup(le32(oldf + ROOT_AT + 40));

	make_dev("old.abs");			/* aliupdate takes the span of the header in flash (from here: old.abs) */
	/* 1: planning: the rootfs job first (at 0x40000, rounded length), the chunk job second */
	reset(0, PSIZE);
	CHECK(plan_file("new.abs", jobs, &nj) == 0 && nj == 2, "plan new.abs: 2 jobs");
	CHECK(jobs[0].rfs == 1 && jobs[0].at == ROOT_AT && jobs[0].off == ROOT_AT && jobs[0].len == len,
	      "rootfs job: at 0x40000, rounded length, first");
	CHECK(jobs[1].rfs == 0 && jobs[1].at == 0 && jobs[1].off == 0 && jobs[1].len == total, "chunk job");
	reset(0, PSIZE);
	CHECK(plan_file("nosq.abs", jobs, &nj) == 0 && nj == 1 && jobs[0].rfs == 0 && jobs[0].len == total,
	      "nosq.abs: chunk job only");
	reset(0, PSIZE);
	CHECK(plan_file("trunc.abs", jobs, &nj) == -1, "trunc.abs refused (squashfs past the file)");
	reset(0, PSIZE);
	CHECK(plan_file("cross.abs", jobs, &nj) == -1, "cross.abs refused (squashfs past maincode_end)");

	/* 2: longer squashfs over the old one (warning: rootfs_data overwritten); chunk and rootfs written */
	make_dev("old.abs");
	reset(0, PSIZE);
	CHECK(update(fxp("new.abs"), 0) == 0, "update new.abs");
	dev = load(DEV_PATH, &dn);
	CHECK(same(dev, newf, 0, total), "chunk written");
	CHECK(same_rootfs(dev + ROOT_AT, newf + ROOT_AT, newn - ROOT_AT, len), "rootfs written, pad 0xFF");
	for (n = total; n < ROOT_AT && dev[n] == 0xFF; n++)
		;
	CHECK(n == ROOT_AT, "pad between chunk and rootfs is 0xFF");
	free(dev);

	/* 3: the same file again: the flash stays as it is */
	snap = load(DEV_PATH, &dn);
	reset(0, PSIZE);
	CHECK(update(fxp("new.abs"), 0) == 0, "update new.abs again");
	dev = load(DEV_PATH, &dn);
	CHECK(!memcmp(dev, snap, PSIZE), "same file again: flash unchanged");
	free(dev);
	free(snap);

	/* 4: shorter squashfs: its end moves back, the old tail beyond the new end stays */
	make_dev("old.abs");
	snap = load(DEV_PATH, &dn);
	reset(0, PSIZE);
	CHECK(update(fxp("short.abs"), 0) == 0, "update short.abs");
	dev = load(DEV_PATH, &dn);
	used = le32(shortf + ROOT_AT + 40);
	CHECK(same_rootfs(dev + ROOT_AT, shortf + ROOT_AT, shortn - ROOT_AT, roundup(used)), "short rootfs written");
	for (n = ROOT_AT + roundup(used); n < PSIZE && dev[n] == 0xFF; n++)
		;
	CHECK(n == PSIZE, "old tail beyond the new rootfs (no jffs2) erased up to maincode_end");
	free(dev);
	free(snap);

	/* 4a: -d: deleted after a write and when nothing had to be written, kept when refused */
	{
		static const char *const src[3] = { "short.abs", "short.abs", "trunc.abs" };
		char cmd[600];
		int k;

		make_dev("old.abs");
		del = 1;
		for (k = 0; k < 3; k++) {
			snprintf(cmd, sizeof(cmd), "cp '%s' /tmp/aliupdate-host/del.abs", fxp(src[k]));
			CHECK(system(cmd) == 0, "copy for -d");
			reset(0, PSIZE);
			touched = 0;
			CHECK(update("/tmp/aliupdate-host/del.abs", 0) == (k == 2), "-d: update");
			CHECK((touched != 0) == (k == 0) && !access("/tmp/aliupdate-host/del.abs", F_OK) == (k == 2),
			      "-d: deleted only when the flash holds it");
		}
		del = 0;
	}

	/* 4b: the same with a jffs2 behind the old rootfs: only the old tail goes, the configuration stays */
	make_dev("old.abs");
	{
		FILE *g = fopen(DEV_PATH, "r+b");
		uint32_t k, o = ROOT_AT + oldlen;

		fseek(g, o, SEEK_SET);
		for (k = 0; k < PSIZE - o; k++)
			fputc(k % 0x10000 == 0 ? 0x85 : k % 0x10000 == 1 ? 0x19 : (int)(k * 7 & 0xFF), g);
		fclose(g);
		snap = load(DEV_PATH, &dn);
		reset(0, PSIZE);
		keep = 1;
		CHECK(update(fxp("short.abs"), 0) == 0, "-p: update short.abs before a jffs2");
		dev = load(DEV_PATH, &dn);
		CHECK(o < PSIZE && !memcmp(dev + o, snap + o, PSIZE - o), "shorter rootfs: the jffs2 is untouched");
		for (n = ROOT_AT + roundup(used); n < o && dev[n] == 0xFF; n++)
			;
		CHECK(n == o && roundup(used) < oldlen, "shorter rootfs: the old tail erased");
		free(dev);
		/* no -p: the configuration goes */
		keep = 0;
		reset(0, PSIZE);
		CHECK(update(fxp("short.abs"), 0) == 0, "no -p: the same file again");
		dev = load(DEV_PATH, &dn);
		for (n = ROOT_AT + roundup(used); n < PSIZE && dev[n] == 0xFF; n++)
			;
		CHECK(n == PSIZE, "no -p: rootfs_data empty");
		free(dev);
		free(snap);

		/* longer rootfs, -p, every block full: refused, nothing written */
		make_dev("old.abs");
		g = fopen(DEV_PATH, "r+b");
		fseek(g, o, SEEK_SET);
		for (k = 0; k < PSIZE - o; k++)
			fputc(k % 0x10000 == 0 ? 0x85 : k % 0x10000 == 1 ? 0x19 : (int)(k * 7 & 0xFF), g);
		fclose(g);
		snap = load(DEV_PATH, &dn);
		keep = 1;
		reset(0, PSIZE);
		CHECK(update(fxp("new.abs"), 0) == 1, "-p: longer rootfs, no room: refused");
		dev = load(DEV_PATH, &dn);
		CHECK(!memcmp(dev, snap, PSIZE), "-p: refused: flash unchanged");
		free(dev);
		free(snap);

		/* longer rootfs, -p, the last blocks free: the blocks in the way move there */
		make_dev("old.abs");
		g = fopen(DEV_PATH, "r+b");
		fseek(g, o, SEEK_SET);
		for (k = 0; k < PSIZE - o; k++) {
			uint32_t b = k / 0x10000, left = (PSIZE - o) / 0x10000 - (ROOT_AT + len - o) / 0x10000;

			fputc(b >= (PSIZE - o) / 0x10000 - (left < 4 ? left : 4) ? 0xFF : k % 0x10000 == 0 ? 0x85 :
			      k % 0x10000 == 1 ? 0x19 : (int)((k * 7 + b) & 0xFF), g);
		}
		fclose(g);
		snap = load(DEV_PATH, &dn);
		reset(0, PSIZE);
		CHECK(update(fxp("new.abs"), 0) == 0, "-p: longer rootfs, room at the end");
		dev = load(DEV_PATH, &dn);
		CHECK(same_rootfs(dev + ROOT_AT, newf + ROOT_AT, newn - ROOT_AT, len), "-p: longer rootfs written");
		for (k = o; k < PSIZE; k += 0x10000) {		/* every old block is somewhere behind the new rootfs */
			for (n = ROOT_AT + len; n < PSIZE && memcmp(dev + n, snap + k, 0x10000); n += 0x10000)
				;
			if (snap[k] == 0x85 && n >= PSIZE)
				break;
		}
		CHECK(k >= PSIZE && ROOT_AT + len > o, "-p: no configuration block lost");
		keep = 0;
		free(dev);
		free(snap);
	}

	/* 5: chunk without a rootfs: as before, the old rootfs stays */
	make_dev("old.abs");
	snap = load(DEV_PATH, &dn);
	reset(0, PSIZE);
	CHECK(update(fxp("nosq.abs"), 0) == 0, "update nosq.abs");
	dev = load(DEV_PATH, &dn);
	CHECK(same(dev, nosq, 0, total), "chunk written (no rootfs)");
	CHECK(same(dev, snap, ROOT_AT, oldlen), "old rootfs untouched");
	free(dev);
	free(snap);

	/* 6: refused files leave the flash alone */
	make_dev("old.abs");
	snap = load(DEV_PATH, &dn);
	reset(0, PSIZE);
	CHECK(update(fxp("trunc.abs"), 0) == 1, "trunc.abs refused");
	reset(0, PSIZE);
	CHECK(update(fxp("cross.abs"), 0) == 1, "cross.abs refused");
	dev = load(DEV_PATH, &dn);
	CHECK(!memcmp(dev, snap, PSIZE), "refused: flash unchanged");
	free(dev);
	free(snap);

	/* 7: backup of maincode = chunk + pad + rootfs; the backup restores; nothing beyond it is touched */
	make_dev("new.abs");
	reset(0, PSIZE);
	CHECK(dump_len(&parts[0], &dn) == 0, "dump_len");
	CHECK(dn == ROOT_AT + len, "dump length: rootfs end, no jffs2");
	fd = open(DUMP_PATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
	CHECK(fd >= 0 && copy_part(&parts[0], fd, 0, &crc, dn) == 0, "dump written and verified");
	close(fd);
	dev = load(DEV_PATH, &n);
	snap = load(DUMP_PATH, &n);
	CHECK(n == dn && !memcmp(snap, dev, dn), "dump == flash [0, end of rootfs)");
	free(dev);
	make_dev("old.abs");
	fd = open(DEV_PATH, O_RDWR);			/* a jffs2 node where rootfs_data starts: the configuration */
	CHECK(fd >= 0 && pwrite(fd, "\x85\x19", 2, dn) == 2, "jffs2 magic put at rootfs_data");
	close(fd);
	reset(0, PSIZE);
	keep = 1;
	CHECK(update(DUMP_PATH, 0) == 0, "the dump written back");
	keep = 0;
	dev = load(DEV_PATH, &n);
	CHECK(!memcmp(dev, snap, dn) && dev[dn] == 0x85 && dev[dn + 2] == 0xA5 && dev[PSIZE - 1] == 0xA5,
	      "restored with -p: rootfs; rootfs_data with jffs2 untouched");
	free(dev);
	free(snap);

	/* 8: whole flash image: maincode = chunk + rootfs, the jffs2 after the rootfs is not written */
	make_dev(NULL);
	make_dev("old.abs");
	reset(POFF, PSIZE);
	parts[1].idx = 4;				/* the chunk after maincode: the flash ends there */
	strcpy(parts[1].name, "osd_string");
	parts[1].off = 0x59C200;
	parts[1].size = 0x5A0000 - 0x59C200;
	parts[1].erase = PIECE;
	nparts = 2;
	{
		FILE *g = fopen("/tmp/aliupdate-host/mtd4.bin", "wb");

		/* read-only partition of the flash: holds the image's bytes (it is only compared) */
		if (!g || fwrite(img + parts[1].off, 1, parts[1].size, g) != parts[1].size)
			exit(2);
		fclose(g);
	}
	CHECK(update(fxp("image.bin"), 0) == 0, "update image.bin");
	dev = load(DEV_PATH, &n);
	used = le32(oldf + ROOT_AT + 40);
	CHECK(same(dev, oldf, 0, total), "image: chunk");
	CHECK(same_rootfs(dev + ROOT_AT, oldf + ROOT_AT, oldn - ROOT_AT, roundup(used)), "image: rootfs");
	CHECK(dev[ROOT_AT + roundup(used)] == 0xFF && dev[PSIZE - 1] == 0xFF,
	      "image: rootfs_data without jffs2 erased (not written from the image)");
	free(dev);

	free(img);
	free(oldf);
	free(newf);
	free(shortf);
	free(nosq);
	printf("host_test: %d checks passed, %d failed\n", passes, fails);
	return fails ? 1 : 0;
}
