/* audiosrc_test.c: host test of sources/mp3_src.c and sources/wav.c (test/audiosrc/run.sh drives it).
     conv FMT IN OUT.ts OUT.es [random]   remux the whole file (reads of random size with "random"), check the TS,
                                          write the TS and the elementary stream (MP3 frames / PCM)
     seek FMT IN PREFIX ms...             seek to each ms, read a window, check its first PES, write PREFIX_<ms>.ts
     cmpes ORIG ES                        find the MP3 elementary stream inside the original file
     cmppcm REF OUT DEC                   s16le stereo: REF averaged by DEC (groups of DEC frames) against OUT
   exit: 0 ok, 1 a check failed, 2 the source refused the file (tsrc_err printed), other: a bug */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tsrc.h"
#include "tsmux.h"

/* the dispatcher's variable (tsrc.c is not linked here: the constructors only set it) */
const char *tsrc_err;

#define ORIGIN 90000u
#define APCM_BYTES 4104
static int nfail;
#define FAIL(...) do { nfail++; if (nfail <= 20) { fprintf(stderr, "  FAIL: " __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* Layer III header, the test's own copy of the table */
static int t_mp3_frame(const uint8_t *p, size_t avail, unsigned *len, unsigned *rate, unsigned *spf)
{
	static const int br1[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
	static const int br2[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 };
	static const int sr[3][3] = { { 44100, 48000, 32000 }, { 22050, 24000, 16000 }, { 11025, 12000, 8000 } };
	int v, bi, si, ver;

	if (avail < 4 || p[0] != 0xff || (p[1] & 0xe0) != 0xe0)
		return 0;
	v = (p[1] >> 3) & 3;
	if (v == 1 || ((p[1] >> 1) & 3) != 1)
		return 0;
	bi = p[2] >> 4;
	si = (p[2] >> 2) & 3;
	if (bi == 0 || bi == 15 || si == 3)
		return 0;
	ver = v == 3 ? 0 : v == 2 ? 1 : 2;
	*rate = sr[ver][si];
	if (ver == 0) {
		*len = 144000u * br1[bi] / *rate + ((p[2] >> 1) & 1);
		*spf = 1152;
	} else {
		*len = 72000u * br2[bi] / *rate + ((p[2] >> 1) & 1);
		*spf = 576;
	}
	return 1;
}

#define NPID 8192
struct chk {
	int wav;			/* the PES payloads are APCM frames */
	int exact;			/* the first PES is at ORIGIN (a whole file); else relative to the first */
	unsigned rate, spf;
	int have_fmt;
	int64_t first_pts;
	int have_first;
	uint64_t n_first, n;		/* frame counter of the first PES, and the next frame */
	int pat, pmt, pmt_bad, pmt_pcr_bad;
	unsigned pmt_pid_seen;
	uint64_t psi_n, psi_gap_max, psi_last_pcr;
	int pcr_seen;
	uint64_t pcr_last, pcr_gap_max, pcr_n;
	int pes_open, pes_sized, pes_has_pts;
	uint8_t *pes;
	size_t pes_len, pes_cap, pes_want;
	int64_t pes_pts;
	uint64_t packets, pes_n, frames, cc_err, sync_err, pts_err;
	int cc[NPID];
	FILE *es;
};

static void chk_init(struct chk *c, int wav, int exact, FILE *es)
{
	int i;

	memset(c, 0, sizeof(*c));
	c->wav = wav;
	c->exact = exact;
	c->es = es;
	for (i = 0; i < NPID; i++)
		c->cc[i] = -1;
}

/* expected PTS of frame n (relative to the first PES when not exact) */
static int64_t expect_pts(const struct chk *c, uint64_t n)
{
	uint64_t f = c->wav ? 1024u : c->spf;

	if (c->exact)
		return ORIGIN + (int64_t)(n * f * 90000u / c->rate);
	return c->first_pts + (int64_t)((n - c->n_first) * f * 90000u / c->rate);
}

static void pes_finish(struct chk *c)
{
	size_t off = 0, nf = 0, i;
	int64_t pts;

	if (!c->pes_open)
		return;
	c->pes_open = 0;
	if (c->pes_sized && c->pes_len != c->pes_want)
		FAIL("PES length %zu, header says %zu", c->pes_len, c->pes_want);
	if (!c->pes_has_pts) {
		FAIL("PES without PTS");
		return;
	}
	pts = c->pes_pts;
	if (!c->have_first) {
		c->have_first = 1;
		c->first_pts = pts;
		c->n_first = c->n;
		if (c->exact && pts != (int64_t)ORIGIN)
			FAIL("first PES PTS %lld, origin %u", (long long)pts, ORIGIN);
	}
	if (!c->wav) {
		/* whole frames, each one a valid Layer III frame of the stream format */
		while (off < c->pes_len) {
			unsigned len, rate, spf;

			if (!t_mp3_frame(c->pes + off, c->pes_len - off, &len, &rate, &spf)) {
				FAIL("bad frame header at PES byte %zu", off);
				break;
			}
			if (!c->have_fmt) {
				c->rate = rate;
				c->spf = spf;
				c->have_fmt = 1;
			} else if (rate != c->rate || spf != c->spf) {
				FAIL("frame format changed");
			}
			if (off + len > c->pes_len) {
				FAIL("frame runs past the PES");
				break;
			}
			off += len;
			nf++;
		}
		if (c->es && c->pes_len)
			fwrite(c->pes, 1, c->pes_len, c->es);
	} else {
		if (c->pes_len % APCM_BYTES) {
			FAIL("PCM PES of %zu bytes", c->pes_len);
		}
		nf = c->pes_len / APCM_BYTES;
		for (i = 0; i < nf; i++) {
			const uint8_t *h = c->pes + i * APCM_BYTES;
			unsigned r = h[4] | h[5] << 8 | h[6] << 16;

			if (memcmp(h, "APCM", 4) || h[7] != 0) {
				FAIL("bad APCM header");
				break;
			}
			if (!c->have_fmt) {
				c->rate = r;
				c->have_fmt = 1;
			} else if (r != c->rate) {
				FAIL("APCM rate changed");
				break;
			}
			if (c->es)
				fwrite(h + 8, 1, 4096, c->es);
		}
		c->spf = 1024;
	}
	/* PTS of the PES's first frame */
	if (c->have_fmt && llabs((long long)(pts - expect_pts(c, c->n))) > (c->exact ? 0 : 1)) {
		c->pts_err++;
		FAIL("PES %llu PTS %lld, expected %lld (frame %llu)", (unsigned long long)c->pes_n, (long long)pts,
		     (long long)expect_pts(c, c->n), (unsigned long long)c->n);
	}
	c->n += nf;
	c->frames += nf;
	c->pes_n++;
}

static void pes_begin(struct chk *c, const uint8_t *pl, size_t plen)
{
	unsigned hdl, flags;

	if (plen < 9 || pl[0] || pl[1] || pl[2] != 1) {
		FAIL("PES start code");
		return;
	}
	c->pes_open = 1;
	c->pes_len = 0;
	c->pes_sized = (pl[4] << 8 | pl[5]) != 0;
	flags = pl[7];
	hdl = pl[8];
	c->pes_has_pts = (flags & 0x80) != 0;
	if (!c->pes_has_pts) {
		FAIL("PES without PTS flag");
	} else {
		c->pes_pts = (int64_t)(((uint64_t)(pl[9] >> 1) & 7) << 30 | (uint64_t)pl[10] << 22 |
				       (uint64_t)(pl[11] >> 1) << 15 | (uint64_t)pl[12] << 7 | (uint64_t)(pl[13] >> 1));
		if (flags & 0x40) {
			int64_t dts = (int64_t)(((uint64_t)(pl[14] >> 1) & 7) << 30 | (uint64_t)pl[15] << 22 |
						(uint64_t)(pl[16] >> 1) << 15 | (uint64_t)pl[17] << 7 | (uint64_t)(pl[18] >> 1));
			if (dts != c->pes_pts)
				FAIL("DTS differs from PTS");
		}
	}
	if (!c->pcr_seen) {
		FAIL("audio PES before any PCR");
	} else if ((int64_t)c->pcr_last > c->pes_pts - 45000) {
		FAIL("PCR %llu ahead of PES PTS %lld", (unsigned long long)c->pcr_last, (long long)c->pes_pts);
	}
	if (c->pes_sized) {
		c->pes_want = (size_t)(pl[4] << 8 | pl[5]) - 3 - hdl;
	} else {
		c->pes_want = 0;
	}
	pl += 9 + hdl;
	plen -= 9 + hdl;
	c->pes_len = 0;
	if (c->pes_cap < plen + 1 || !c->pes) {
		size_t cap = plen + 65536;

		c->pes = realloc(c->pes, cap);
		c->pes_cap = cap;
	}
	memcpy(c->pes, pl, plen);
	c->pes_len = plen;
}

static void pes_append(struct chk *c, const uint8_t *pl, size_t plen)
{
	if (c->pes_len + plen > c->pes_cap) {
		size_t cap = c->pes_len + plen + 65536;
		uint8_t *q = realloc(c->pes, cap);

		if (!q) {
			FAIL("out of memory");
			exit(3);
		}
		c->pes = q;
		c->pes_cap = cap;
	}
	memcpy(c->pes + c->pes_len, pl, plen);
	c->pes_len += plen;
}

static void psi_packet(struct chk *c, uint16_t pid, const uint8_t *pl, size_t plen, int pusi)
{
	const uint8_t *sec;
	unsigned tid, sl, pil, i;

	if (!pusi || plen < 2)
		return;
	sec = pl + 1 + pl[0];
	tid = sec[0];
	sl = (sec[1] & 0xf) << 8 | sec[2];
	if (pid == 0 && tid == 0) {
		c->pat = 1;
		c->psi_n++;
		if (c->psi_n > 1 && c->pcr_last - c->psi_last_pcr > c->psi_gap_max)
			c->psi_gap_max = c->pcr_last - c->psi_last_pcr;
		c->psi_last_pcr = c->pcr_last;
	}
	if (pid == 0x100 && tid == 2) {
		const uint8_t *p, *end;

		c->pmt = 1;
		c->pmt_pid_seen = (sec[8] & 0x1f) << 8 | sec[9];
		if (c->pmt_pid_seen != 0x103)
			c->pmt_pcr_bad = 1;
		pil = (sec[10] & 0xf) << 8 | sec[11];
		p = sec + 12 + pil;
		end = sec + 3 + sl - 4;
		i = 0;
		while (p + 5 <= end) {
			unsigned type = p[0], epid = (p[1] & 0x1f) << 8 | p[2], il = (p[3] & 0xf) << 8 | p[4];

			i++;
			if (c->wav) {
				if (type != 0x80 || epid != 0x102)
					c->pmt_bad = 1;
			} else if (type != 0x03 || epid != 0x102) {
				c->pmt_bad = 1;
			}
			p += 5 + il;
		}
		if (i != 1)
			c->pmt_bad = 1;
	}
}

static void ts_packet(struct chk *c, const uint8_t *p)
{
	unsigned pid, afc, cc, af = 0;
	int pusi;
	const uint8_t *pl = NULL;
	size_t plen = 0;

	c->packets++;
	if (p[0] != 0x47) {
		c->sync_err++;
		FAIL("TS sync byte");
		return;
	}
	pid = (p[1] & 0x1f) << 8 | p[2];
	pusi = (p[1] & 0x40) != 0;
	afc = (p[3] >> 4) & 3;
	cc = p[3] & 15;
	if (afc & 2) {
		af = p[4] + 1;
		if (af > 184) {
			c->sync_err++;
			FAIL("adaptation field length");
			return;
		}
		if (af >= 7 && (p[5] & 0x10)) {
			uint64_t pcr = (uint64_t)p[6] << 25 | (uint64_t)p[7] << 17 | (uint64_t)p[8] << 9 |
				       (uint64_t)p[9] << 1 | (uint64_t)p[10] >> 7;

			if (c->pcr_seen) {
				if (pcr < c->pcr_last)
					FAIL("PCR decreases");
				if (pcr - c->pcr_last > c->pcr_gap_max)
					c->pcr_gap_max = pcr - c->pcr_last;
			}
			c->pcr_seen = 1;
			c->pcr_last = pcr;
			c->pcr_n++;
		}
	}
	if (afc & 1) {
		pl = p + 4 + af;
		plen = 188 - 4 - af;
		if (pid != 0x103 && c->cc[pid] >= 0 && cc != (unsigned)((c->cc[pid] + 1) & 15))
			c->cc_err++;
		c->cc[pid] = (int)cc;
	}
	if (pid == 0 || pid == 0x100) {
		if (pl)
			psi_packet(c, (uint16_t)pid, pl, plen, pusi);
		return;
	}
	if (pid == 0x102 && pl) {
		if (pusi) {
			pes_finish(c);
			if (plen < 9 || plen < 9u + pl[8]) {
				FAIL("PES header runs past the packet");
				return;
			}
			pes_begin(c, pl, plen);
		} else if (c->pes_open) {
			pes_append(c, pl, plen);
		}
	}
}

/* the packets written by the source, through the checker */
static int feed(struct chk *c, const uint8_t *buf, size_t n)
{
	size_t i;

	if (n % 188)
		FAIL("read returned %zu bytes: not whole packets", n);
	for (i = 0; i + 188 <= n; i += 188)
		ts_packet(c, buf + i);
	return 0;
}

static struct tsrc *open_fmt(const char *fmt, int fd)
{
	if (!strcmp(fmt, "mp3"))
		return tsrc_mp3_open(fd);
	if (!strcmp(fmt, "wav"))
		return tsrc_wav_open(fd);
	fprintf(stderr, "unknown format %s\n", fmt);
	exit(4);
}

static int do_conv(const char *fmt, const char *in, const char *outts, const char *outes, int random)
{
	int fd = open(in, O_RDONLY), rc = 0;
	struct tsrc *s;
	struct chk c;
	FILE *ts = NULL, *es = NULL;
	uint8_t *buf;
	ssize_t r;
	unsigned long long tsms;

	if (fd < 0) {
		perror(in);
		return 4;
	}
	s = open_fmt(fmt, fd);
	if (!s) {
		printf("REFUSED err=%s\n", tsrc_err ? tsrc_err : "(none)");
		close(fd);
		return 2;
	}
	printf("name=%s duration_ms=%lld origin=%llu\n", s->name, (long long)s->duration_ms,
	       (unsigned long long)s->origin);
	if (s->origin != ORIGIN)
		FAIL("origin %llu", (unsigned long long)s->origin);
	if (outts)
		ts = fopen(outts, "wb");
	if (outes)
		es = fopen(outes, "wb");
	chk_init(&c, !strcmp(fmt, "wav"), 1, es);
	buf = malloc(16384);
	srand(12345);
	for (;;) {
		size_t max = random ? 4096 + (size_t)(rand() % 12288) : 4096;

		r = s->ops->read(s, buf, max);
		if (r < 0) {
			FAIL("read error");
			break;
		}
		if (r == 0)
			break;
		if (ts)
			fwrite(buf, 1, (size_t)r, ts);
		feed(&c, buf, (size_t)r);
	}
	pes_finish(&c);
	if (!c.pat || !c.pmt)
		FAIL("PAT or PMT missing");
	if (c.pmt_bad)
		FAIL("PMT: stream type / PID wrong");
	if (c.pmt_pcr_bad)
		FAIL("PMT: PCR PID wrong");
	if (c.pcr_n == 0)
		FAIL("no PCR");
	if (c.pes_n == 0 && s->duration_ms > 0)
		FAIL("no audio PES");
	if (c.cc_err)
		FAIL("continuity counter errors: %llu", (unsigned long long)c.cc_err);
	s->ops->close(s);
	if (ts)
		fclose(ts);
	if (es)
		fclose(es);
	free(buf);
	free(c.pes);
	tsms = c.have_fmt ? (unsigned long long)(c.frames * c.spf * 1000u / c.rate) : 0;
	printf("conv packets=%llu pes=%llu frames=%llu psi=%llu pcr=%llu pcr_gap_max=%llu psi_gap_max=%llu "
	       "cc_err=%llu pts_err=%llu rate=%u spf=%u ts_ms=%llu first_pts=%lld fails=%d\n",
	       (unsigned long long)c.packets, (unsigned long long)c.pes_n, (unsigned long long)c.frames,
	       (unsigned long long)c.psi_n, (unsigned long long)c.pcr_n, (unsigned long long)c.pcr_gap_max,
	       (unsigned long long)c.psi_gap_max, (unsigned long long)c.cc_err, (unsigned long long)c.pts_err,
	       c.rate, c.spf, tsms, (long long)c.first_pts, nfail);
	if (nfail)
		rc = 1;
	return rc;
}

static int do_seek(const char *fmt, const char *in, const char *prefix, int argc, char **argv)
{
	int fd = open(in, O_RDONLY), i, rc = 0;
	struct tsrc *s;
	uint8_t *buf;

	if (fd < 0) {
		perror(in);
		return 4;
	}
	s = open_fmt(fmt, fd);
	if (!s) {
		printf("REFUSED err=%s\n", tsrc_err ? tsrc_err : "(none)");
		return 2;
	}
	buf = malloc(16384);
	for (i = 0; i < argc; i++) {
		long long ms = atoll(argv[i]);
		long long ret = s->ops->seek(s, ms);
		char name[512];
		FILE *ts;
		size_t total = 0;
		struct chk c;
		long long dpts = 0;
		unsigned long long frames_ms = 0;

		nfail = 0;
		if (ret < 0) {
			printf("seek req=%lld refused\n", ms);
			rc = 1;
			continue;
		}
		snprintf(name, sizeof(name), "%s_%lld.ts", prefix, ms);
		ts = fopen(name, "wb");
		chk_init(&c, !strcmp(fmt, "wav"), 0, NULL);
		int eof = 0;

		while (total < 131072) {
			ssize_t r = s->ops->read(s, buf, 4096 + (size_t)(total % 3) * 2048);

			if (r < 0) {
				FAIL("read error");
				break;
			}
			if (r == 0) {
				eof = 1;
				break;
			}
			fwrite(buf, 1, (size_t)r, ts);
			feed(&c, buf, (size_t)r);
			total += (size_t)r;
		}
		fclose(ts);
		/* a window cut by its size may end inside a PES: that one is not checked */
		if (eof)
			pes_finish(&c);
		c.pes_open = 0;
		if (c.have_first) {
			dpts = (long long)c.first_pts - (long long)(ORIGIN + ret * 90);
			frames_ms = (unsigned long long)(c.spf ? c.spf : 1);
		}
		printf("seek req=%lld ret=%lld dpts=%lld pes=%llu fails=%d frame_ticks=%llu\n", ms, ret, dpts,
		       (unsigned long long)c.pes_n, nfail, (unsigned long long)(c.spf && c.rate ?
		       (unsigned long long)c.spf * 90000u / c.rate : 0));
		(void)frames_ms;
		if (nfail)
			rc = 1;
		free(c.pes);
		if (!c.have_first && ms < s->duration_ms && ret < s->duration_ms) {
			printf("  no audio PES in the window\n");
			rc = 1;
		}
		s->ops->seek(s, 0);
	}
	free(buf);
	s->ops->close(s);
	return rc;
}

static uint8_t *slurp(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	long sz;
	uint8_t *b;

	if (!f) {
		perror(path);
		exit(4);
	}
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	b = malloc(sz ? (size_t)sz : 1);
	if (fread(b, 1, (size_t)sz, f) != (size_t)sz) {
		perror("read");
		exit(4);
	}
	fclose(f);
	*len = (size_t)sz;
	return b;
}

static int do_cmpes(const char *orig, const char *es)
{
	size_t ol, el, k, i;
	uint8_t *o = slurp(orig, &ol), *e = slurp(es, &el);
	int match = 0;
	long long found = -1;

	if (el >= 64) {
		for (k = 0; k + 64 <= ol; k++)
			if (!memcmp(o + k, e, 64)) {
				found = (long long)k;
				break;
			}
	}
	if (found >= 0 && (size_t)found + el <= ol) {
		match = 1;
		for (i = 0; i < el; i++)
			if (o[(size_t)found + i] != e[i]) {
				match = 0;
				break;
			}
	}
	printf("cmpes k=%lld len=%zu olen=%zu match=%d\n", found, el, ol, match);
	free(o);
	free(e);
	return match ? 0 : 1;
}

static int16_t s16at(const uint8_t *p)
{
	return (int16_t)(p[0] | p[1] << 8);
}

static int do_cmppcm(const char *ref, const char *out, int dec)
{
	size_t rl, ol, refs, nref, k, i;
	uint8_t *r = slurp(ref, &rl), *o = slurp(out, &ol);
	int dl = 0, dr = 0, nonzero_tail = 0;

	refs = rl / 4;
	nref = (refs + dec - 1) / dec;
	for (k = 0; k < nref; k++) {
		long sl = 0, sr = 0;

		for (i = 0; i < (size_t)dec; i++) {
			size_t f = k * dec + i;

			if (f < refs) {
				sl += s16at(r + f * 4);
				sr += s16at(r + f * 4 + 2);
			}
		}
		sl /= dec;
		sr /= dec;
		if (k * 4 + 4 <= ol) {
			long a = s16at(o + k * 4) - sl, b = s16at(o + k * 4 + 2) - sr;

			if (a < 0)
				a = -a;
			if (b < 0)
				b = -b;
			if (a > dl)
				dl = (int)a;
			if (b > dr)
				dr = (int)b;
		}
	}
	for (k = nref * 4; k < ol; k++)
		if (o[k]) {
			nonzero_tail = 1;
			break;
		}
	printf("cmppcm ref_frames=%zu out_bytes=%zu dec=%d maxdiff_l=%d maxdiff_r=%d tail_nonzero=%d\n", nref, ol, dec,
	       dl, dr, nonzero_tail);
	free(r);
	free(o);
	return (ol / 4 >= nref && dl <= 1 && dr <= 1 && !nonzero_tail) ? 0 : 1;
}

int main(int argc, char **argv)
{
	if (argc >= 5 && !strcmp(argv[1], "conv"))
		return do_conv(argv[2], argv[3], argv[4], argc > 5 && strcmp(argv[5], "-") ? argv[5] : NULL,
			       argc > 6 && !strcmp(argv[6], "random"));
	if (argc >= 5 && !strcmp(argv[1], "seek"))
		return do_seek(argv[2], argv[3], argv[4], argc - 5, argv + 5);
	if (argc == 4 && !strcmp(argv[1], "cmpes"))
		return do_cmpes(argv[2], argv[3]);
	if (argc == 5 && !strcmp(argv[1], "cmppcm"))
		return do_cmppcm(argv[2], argv[3], atoi(argv[4]));
	fprintf(stderr, "usage: see audiosrc_test.c\n");
	return 4;
}
