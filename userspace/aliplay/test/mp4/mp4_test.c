/* mp4_test.c: host test of sources/mp4.c (run.sh drives it).
     mp4_test remux IN.mp4 OUT.ts          all of the source's output into OUT.ts
     mp4_test seek IN.mp4 MS OUT.ts        seek to MS, then the output for 2 s of media (PCR) into OUT.ts
     mp4_test pipes OUT.ts IN [IN2]       fragmented MP4 through one or two pipes (a child process writes each)
     mp4_test check FILE.ts                TS checks: PSI first, PCR (monotonic, >= 40 ms apart), PES (DTS monotonic,
                                           IDR PES start with SPS PPS, ADTS frames add up to the PES payload)
     mp4_test fuzz IN.mp4 N SEED DIR       N damaged copies (cut, bytes flipped in the head / the tail) in DIR: open,
                                           read to the end, a few seeks; must not crash or hang */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tsmux.h"
#include "tsrc.h"

const char *tsrc_err;

#define PKT 188
#define BUFSZ (64 * 1024)

static int errors;

static void fail(const char *what, long long a)
{
	if (errors < 20)
		printf("FAIL %s (%lld)\n", what, a);
	errors++;
}

static int open_src(const char *path, struct tsrc **out)
{
	int fd = open(path, O_RDONLY);
	struct tsrc *s;

	if (fd < 0) {
		perror(path);
		return -1;
	}
	tsrc_err = NULL;
	s = tsrc_mp4_open(fd);
	if (!s) {
		printf("NULL: %s\n", tsrc_err ? tsrc_err : "not an MP4 file");
		close(fd);
		return 1;
	}
	*out = s;
	return 0;
}

static int drain(struct tsrc *s, const char *out_path);

/* a pipe fed with the file by a child, in pieces of odd sizes */
static int feed_pipe(const char *path)
{
	int p[2];
	pid_t pid;

	if (pipe(p)) {
		perror("pipe");
		exit(1);
	}
	pid = fork();
	if (!pid) {
		static uint8_t buf[5000];
		int fd = open(path, O_RDONLY);
		unsigned k = 1;
		ssize_t n;

		close(p[0]);
		while ((n = read(fd, buf, k = (k * 7919 + 13) % sizeof buf + 1)) > 0)
			if (write(p[1], buf, (size_t)n) != n)
				break;
		_exit(0);
	}
	close(p[1]);
	return p[0];
}

static int cmd_pipes(const char *out_path, const char *in, const char *in2)
{
	int a = feed_pipe(in), b = in2 ? feed_pipe(in2) : -1;
	struct tsrc *s;

	signal(SIGPIPE, SIG_IGN);
	tsrc_err = NULL;
	s = tsrc_fmp4_open(a, b, NULL, 0);
	if (!s) {
		printf("NULL: %s\n", tsrc_err ? tsrc_err : "?");
		return 2;
	}
	return drain(s, out_path);
}

static int cmd_remux(const char *in, const char *out_path)
{
	struct tsrc *s;
	int r = open_src(in, &s);

	if (r)
		return r > 0 ? 2 : 1;
	return drain(s, out_path);
}

static int drain(struct tsrc *s, const char *out_path)
{
	static uint8_t buf[BUFSZ];
	FILE *f;
	long long total = 0;

	printf("name=%s duration_ms=%lld origin=%llu\n", s->name, (long long)s->duration_ms,
	       (unsigned long long)s->origin);
	f = fopen(out_path, "wb");
	if (!f) {
		perror(out_path);
		return 1;
	}
	for (;;) {
		ssize_t n = s->ops->read(s, buf, sizeof buf);

		if (n < 0) {
			printf("read error\n");
			return 1;
		}
		if (!n)
			break;
		if (n % PKT) {
			printf("FAIL read returned %lld bytes, not whole packets\n", (long long)n);
			return 1;
		}
		fwrite(buf, 1, (size_t)n, f);
		total += n;
	}
	fclose(f);
	printf("bytes=%lld packets=%lld\n", total, total / PKT);
	s->ops->close(s);
	return 0;
}

/* the PCR of a TS packet (27 MHz base in 90 kHz units), or -1 */
static int64_t pkt_pcr(const uint8_t *p)
{
	if ((p[3] & 0x20) && p[4] >= 7 && (p[5] & 0x10))
		return (int64_t)((uint64_t)p[6] << 25 | (uint64_t)p[7] << 17 | (uint64_t)p[8] << 9 | (uint64_t)p[9] << 1 |
				 p[10] >> 7);
	return -1;
}

static int cmd_seek(const char *in, long long ms, const char *out_path)
{
	static uint8_t buf[BUFSZ];
	struct tsrc *s;
	FILE *f;
	long long ret, first_pcr = -1, last_pcr = -1, total = 0;
	int done = 0, cut_at = -1, cut[2] = {0, 0}, r = open_src(in, &s);

	if (r)
		return r > 0 ? 2 : 1;
	ret = s->ops->seek(s, ms);
	printf("requested_ms=%lld returned_ms=%lld duration_ms=%lld\n", ms, ret, (long long)s->duration_ms);
	if (ret < 0)
		return 1;
	f = fopen(out_path, "wb");
	if (!f)
		return 1;
	/* after 2 s of media (PCR), each of the two PIDs is cut before its next PES: the output ends on whole PES */
	while (!done) {
		ssize_t n = s->ops->read(s, buf, sizeof buf);
		size_t i;

		if (n < 0)
			return 1;
		if (!n)
			break;
		for (i = 0; i + PKT <= (size_t)n && !done; i += PKT) {
			uint16_t pid = (uint16_t)((buf[i + 1] & 0x1f) << 8 | buf[i + 2]);
			int which = pid == TSMUX_VIDEO_PID ? 0 : pid == TSMUX_AUDIO_PID ? 1 : -1;
			int64_t pcr = pkt_pcr(buf + i);

			if (cut_at < 0 && pcr >= 0) {
				if (first_pcr < 0)
					first_pcr = pcr;
				if (pcr - first_pcr >= 2 * 90000)
					cut_at = 1;
			}
			if (cut_at > 0 && which >= 0 && (buf[i + 1] & 0x40))
				cut[which] = 1;
			if (which >= 0 && cut[which])
				continue;
			fwrite(buf + i, 1, PKT, f);
			total += PKT;
			last_pcr = pcr >= 0 ? pcr : last_pcr;
			done = cut[0] && cut[1];
		}
	}
	fclose(f);
	printf("read_media_ms=%lld bytes=%lld\n", first_pcr < 0 ? 0 : (last_pcr - first_pcr) / 90, total);
	s->ops->close(s);
	return 0;
}

/* ---- check ---- */

struct stat_ts {
	uint16_t pid;
	int active;
	uint8_t *buf;
	size_t len, cap;
	uint64_t pes_len;		/* the PES packet length field (0: unbounded) */
	uint64_t hdl;			/* the PES header data length (the bytes after its flags, before the payload) */
	int has_pts, has_dts;
	int64_t pts, dts;
	long pes_no;
};

static int vstype, astype;
static long pkts, pcrs, vpes, vidr, apes, aframes, adts_bad, pat_pmt_ok, pcr_bad, dts_bad;
static int64_t first_pcr, last_pcr = -1, min_gap = -1, max_gap;
static int64_t vfirst_pts = -1, vfirst_dts = -1, afirst_pts = -1;
static int64_t last_vdts = -1, last_adts = -1;
static int first_is_pat = 0, pmt_seen = 0;
static long pkt_of_first_pcr = -1, pkt_of_first_es = -1;
static int gaps_shown;
static char vnals[64];
static int first_idr;

static void pes_done(struct stat_ts *p)
{
	size_t i;
	int64_t key;

	if (!p->active)
		return;
	p->active = 0;
	if (p->pes_len && p->len + 3 + p->hdl != p->pes_len)	/* the length counts the header fields and the payload */
		fail("PES length field does not match the PES payload", (long long)p->pes_no);
	key = p->has_dts ? p->dts : p->pts;
	if (p->pid == TSMUX_VIDEO_PID) {
		int nal[32], nn = 0, sawidr = 0;
		vpes++;
		if (vfirst_pts < 0 && p->has_pts) {
			vfirst_pts = p->pts;
			vfirst_dts = p->has_dts ? p->dts : p->pts;
		}
		if (!(p->len >= 5 && p->buf[0] == 0 && p->buf[1] == 0 && p->buf[2] == 0 && p->buf[3] == 1))
			fail("video PES does not start with a 4-byte start code", (long long)p->pes_no);
		for (i = 0; i + 3 < p->len && nn < 32; i++) {
			if (p->buf[i] == 0 && p->buf[i + 1] == 0 && p->buf[i + 2] == 1) {
				nal[nn++] = p->buf[i + 3] & 0x1f;
				i += 2;
			}
		}
		for (i = 0; i < (size_t)nn; i++) {
			if (nal[i] == 5) {
				sawidr = 1;
				break;
			}
			if (nal[i] == 1)
				break;
		}
		if (vpes == 1) {
			first_idr = sawidr;
			for (i = 0; i < (size_t)nn && i < 60; i++)
				vnals[i] = (char)('0' + nal[i] % 10);
		}
		if (sawidr) {
			vidr++;
			if (nn < 3 || nal[0] != 7 || nal[1] != 8)
				fail("IDR PES does not start with SPS PPS", (long long)p->pes_no);
		}
		if (p->has_pts && p->pts < p->dts)
			fail("video PTS < DTS", (long long)p->pes_no);
		if (last_vdts >= 0 && key < last_vdts) {
			dts_bad++;
			fail("video DTS goes back", (long long)p->pes_no);
		}
		last_vdts = key;
	} else if (p->pid == TSMUX_AUDIO_PID) {
		apes++;
		if (afirst_pts < 0 && p->has_pts)
			afirst_pts = p->pts;
		if (astype == 0x0f) {
			size_t q = 0;
			while (q + 7 <= p->len) {
				size_t fl;

				if (p->buf[q] != 0xff || (p->buf[q + 1] & 0xf6) != 0xf0) {
					adts_bad++;
					break;
				}
				fl = (size_t)(p->buf[q + 3] & 3) << 11 | (size_t)p->buf[q + 4] << 3 | p->buf[q + 5] >> 5;
				if (fl < 7 || q + fl > p->len) {
					adts_bad++;
					break;
				}
				q += fl;
				aframes++;
			}
			if (q != p->len) {
				adts_bad++;
				fail("ADTS frames do not add up to the PES payload", (long long)p->pes_no);
			}
		} else if (astype == 0x81 || astype == 0x87) {
			if (p->len < 2 || p->buf[0] != 0x0b || p->buf[1] != 0x77)
				fail("AC-3 PES does not start with the sync word", (long long)p->pes_no);
			aframes++;
		} else if (astype == 0x03) {
			if (p->len < 2 || p->buf[0] != 0xff || (p->buf[1] & 0xe0) != 0xe0)
				fail("MPEG audio PES does not start with a frame sync", (long long)p->pes_no);
			aframes++;
		}
		if (last_adts >= 0 && key < last_adts)
			fail("audio DTS goes back", (long long)p->pes_no);
		last_adts = key;
	}
	free(p->buf);
	p->buf = NULL;
	p->len = p->cap = 0;
}

static void pes_add(struct stat_ts *p, const uint8_t *d, size_t n)
{
	if (p->len + n > p->cap) {
		size_t cap = (p->len + n) * 2 + 4096;
		uint8_t *nb = realloc(p->buf, cap);

		if (!nb) {
			fail("out of memory in check", 0);
			exit(1);
		}
		p->buf = nb;
		p->cap = cap;
	}
	memcpy(p->buf + p->len, d, n);
	p->len += n;
}

static void parse_pmt(const uint8_t *pl, size_t n)
{
	size_t p, sl, pi, end;

	if (n < 1)
		return;
	p = 1 + pl[0];			/* pointer field */
	if (p + 12 > n || pl[p] != 0x02)
		return;
	sl = (size_t)(pl[p + 1] & 15) << 8 | pl[p + 2];
	pmt_seen = 1;
	pi = p + 12 + ((size_t)(pl[p + 10] & 15) << 8 | pl[p + 11]);
	end = p + 3 + sl - 4;
	if (end > n)
		end = n;
	while (pi + 5 <= end) {
		uint16_t pid = (uint16_t)((pl[pi + 1] & 0x1f) << 8 | pl[pi + 2]);
		size_t il = (size_t)(pl[pi + 3] & 15) << 8 | pl[pi + 4];

		if (pid == TSMUX_VIDEO_PID)
			vstype = pl[pi];
		if (pid == TSMUX_AUDIO_PID)
			astype = pl[pi];
		pi += 5 + il;
	}
}

static int cmd_check(const char *path)
{
	static uint8_t pkt[PKT];
	FILE *f = fopen(path, "rb");
	struct stat_ts tab[3];
	long n = 0;
	int64_t gap = 0;
	uint8_t pmt[PKT];
	size_t pmtn = 0;
	int i;

	if (!f) {
		perror(path);
		return 1;
	}
	memset(tab, 0, sizeof tab);
	pkt_of_first_pcr = -1;
	pkt_of_first_es = -1;
	tab[0].pid = TSMUX_VIDEO_PID;
	tab[1].pid = TSMUX_AUDIO_PID;
	tab[2].pid = 0xffff;
	while (fread(pkt, 1, PKT, f) == PKT) {
		uint16_t pid = (uint16_t)((pkt[1] & 0x1f) << 8 | pkt[2]);
		int pusi = pkt[1] & 0x40, afc = pkt[3] >> 4 & 3;
		size_t off = 4;
		int64_t pcr;

		if (pkt[0] != 0x47)
			fail("lost sync byte", n);
		pkts++;
		if (n == 0)
			first_is_pat = pid == 0 && pusi;
		if (afc & 2)
			off += 1 + pkt[4];
		if (off > PKT)
			off = PKT;
		if ((pcr = pkt_pcr(pkt)) >= 0) {
			pcrs++;
			if (pkt_of_first_pcr < 0)
				pkt_of_first_pcr = n;
			if (last_pcr >= 0) {
				gap = pcr - last_pcr;
				if (gap < 0) {
					pcr_bad++;
					fail("PCR goes back", n);
				} else if (gap < 3600) {
					pcr_bad++;
					fail("PCR advances less than 40 ms", n);
				}
				if (min_gap < 0 || gap < min_gap)
					min_gap = gap;
				if (gap > max_gap)
					max_gap = gap;
				if (gap > 9000 && gaps_shown++ < 5)
					printf("pcr gap %lld ms at packet %ld (pcr %lld ms)\n", (long long)(gap / 90), n,
					       (long long)(pcr / 90));
			} else {
				first_pcr = pcr;
			}
			last_pcr = pcr;
		}
		if (pid == 0 || pid == TSMUX_PMT_PID) {
			if (pid == TSMUX_PMT_PID && pusi && !pmtn && (afc & 1) && off < PKT) {
				pmtn = PKT - off;		/* the PMT section is in this one packet */
				memcpy(pmt, pkt + off, pmtn);
				parse_pmt(pmt, pmtn);
			}
			if (pid == 0 && pusi)
				pat_pmt_ok++;
		} else if (pid == TSMUX_VIDEO_PID || pid == TSMUX_AUDIO_PID) {
			int which = pid == TSMUX_VIDEO_PID ? 0 : 1;
			struct stat_ts *p = &tab[which];

			if (pkt_of_first_es < 0)
				pkt_of_first_es = n;
			if (pusi) {
				size_t pl = off;

				pes_done(p);
				if (pl + 9 <= PKT && pkt[pl] == 0 && pkt[pl + 1] == 0 && pkt[pl + 2] == 1) {
					size_t hl = pkt[pl + 8];
					uint8_t flags = pkt[pl + 7];

					p->pes_len = (uint64_t)pkt[pl + 4] << 8 | pkt[pl + 5];
					p->hdl = hl;
					p->has_pts = (flags & 0x80) != 0;
					p->has_dts = (flags & 0x40) != 0;
					if (p->has_pts && pl + 14 <= PKT)
						p->pts = (int64_t)(((uint64_t)(pkt[pl + 9] >> 1 & 7) << 30) |
							  (uint64_t)pkt[pl + 10] << 22 | (uint64_t)(pkt[pl + 11] >> 1) << 15 |
							  (uint64_t)pkt[pl + 12] << 7 | (pkt[pl + 13] >> 1));
					if (p->has_dts && pl + 19 <= PKT)
						p->dts = (int64_t)(((uint64_t)(pkt[pl + 14] >> 1 & 7) << 30) |
							  (uint64_t)pkt[pl + 15] << 22 | (uint64_t)(pkt[pl + 16] >> 1) << 15 |
							  (uint64_t)pkt[pl + 17] << 7 | (pkt[pl + 18] >> 1));
					if (!p->has_dts)
						p->dts = p->pts;
					if (pl + 9 + hl > PKT) {
						fail("PES header overflows the packet", n);
						continue;
					}
					pl += 9 + hl;
					p->active = 1;
					p->pes_no++;
					if (pl < PKT)
						pes_add(p, pkt + pl, PKT - pl);
				} else {
					fail("PES start code missing", n);
				}
			} else if (p->active && off < PKT) {
				pes_add(p, pkt + off, PKT - off);
			}
		}
		n++;
	}
	fclose(f);
	for (i = 0; i < 2; i++)
		pes_done(&tab[i]);
	if (!pmt_seen)
		fail("no PMT", 0);
	if (!first_is_pat)
		fail("the first packet is not the PAT", 0);
	if (pkt_of_first_pcr < 0)
		fail("no PCR", 0);
	else if (pkt_of_first_es >= 0 && pkt_of_first_pcr > pkt_of_first_es)
		fail("the first PCR comes after the first PES", pkt_of_first_pcr);
	if (pkt_of_first_es < 0)
		fail("no PES", 0);

	printf("packets=%ld pat_pmt=%ld pcrs=%ld pcr_gap_ms=%lld..%lld first_pcr_ms=%lld\n", pkts, pat_pmt_ok, pcrs,
	       (long long)(min_gap < 0 ? 0 : min_gap / 90), (long long)(max_gap / 90), (long long)(first_pcr / 90));
	printf("video: stream_type=0x%02x pes=%ld idr_pes=%ld first_pts_ms=%lld first_dts_ms=%lld first_is_idr=%d "
	       "first_nals=%.12s\n", vstype, vpes, vidr, (long long)(vfirst_pts < 0 ? -1 : (vfirst_pts - 90000) / 90),
	       (long long)(vfirst_dts < 0 ? -1 : (vfirst_dts - 90000) / 90), first_idr, vnals);
	printf("audio: stream_type=0x%02x pes=%ld frames=%ld first_pts_ms=%lld adts_bad=%ld\n", astype, apes, aframes,
	       (long long)(afirst_pts < 0 ? -1 : (afirst_pts - 90000) / 90), adts_bad);
	if (vfirst_pts >= 0 && afirst_pts >= 0) {
		int64_t d = (afirst_pts - vfirst_pts) / 90;

		printf("av_start_diff_ms=%lld\n", (long long)d);	/* the seek test checks it (run.sh) */
	}
	printf("%s (%d errors)\n", errors ? "RESULT FAIL" : "RESULT OK", errors);
	return errors ? 1 : 0;
}

/* ---- fuzz ---- */

static long nreads;

static int fuzz_one(const uint8_t *src, size_t size, const char *scratch, unsigned seed, long *opened)
{
	static uint8_t buf[BUFSZ];
	size_t len = size, head = size < 65536 ? size : 65536, k;
	uint8_t *copy;
	FILE *f;
	int fd, nflip, mode = rand() % 3;
	struct tsrc *s;
	long calls = 0;

	(void)seed;
	copy = malloc(size);
	if (!copy)
		return 1;
	memcpy(copy, src, size);
	if (mode == 0) {
		len = size ? (size_t)rand() % size : 0;
	} else {
		nflip = 1 + rand() % 8;
		for (k = 0; k < (size_t)nflip && size; k++) {
			size_t pos = rand() & 1 ? (size_t)rand() % head : size - 1 - (size_t)rand() % head;

			copy[pos] = mode == 1 ? (uint8_t)rand() : (rand() & 1 ? 0 : 0xff);
		}
	}
	f = fopen(scratch, "wb");
	if (!f) {
		free(copy);
		return 1;
	}
	fwrite(copy, 1, len, f);
	fclose(f);
	free(copy);

	fd = open(scratch, O_RDONLY);
	if (fd < 0)
		return 1;
	tsrc_err = NULL;
	s = tsrc_mp4_open(fd);
	if (!s) {
		close(fd);
		return 0;
	}
	(*opened)++;
	for (;;) {
		ssize_t n;

		if (++calls > 200000) {
			printf("HANG in %s\n", scratch);
			return 1;
		}
		if (calls == 50 && s->duration_ms > 0)
			s->ops->seek(s, (long long)rand() % s->duration_ms);
		n = s->ops->read(s, buf, sizeof buf);
		if (n < 0)
			break;
		if (n == 0)
			break;
		if (n % PKT) {
			printf("FAIL partial packets from %s\n", scratch);
			return 1;
		}
		nreads++;
	}
	s->ops->close(s);
	return 0;
}

static int cmd_fuzz(const char *in, long iters, unsigned seed, const char *dir)
{
	FILE *f = fopen(in, "rb");
	struct stat st;
	uint8_t *data;
	size_t size;
	long i, opened = 0, bad = 0;
	char scratch[512];

	if (!f || fstat(fileno(f), &st))
		return 1;
	size = (size_t)st.st_size;
	data = malloc(size);
	if (!data || fread(data, 1, size, f) != size)
		return 1;
	fclose(f);
	srand(seed);
	snprintf(scratch, sizeof scratch, "%s/fuzz.mp4", dir);
	for (i = 0; i < iters; i++) {
		if (fuzz_one(data, size, scratch, seed, &opened))
			bad++;
	}
	printf("fuzz iterations=%ld opened=%ld reads=%ld bad=%ld\n", iters, opened, nreads, bad);
	free(data);
	return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
	if ((argc == 4 || argc == 5) && !strcmp(argv[1], "pipes"))
		return cmd_pipes(argv[2], argv[3], argc == 5 ? argv[4] : NULL);
	if (argc >= 4 && !strcmp(argv[1], "remux"))
		return cmd_remux(argv[2], argv[3]);
	if (argc >= 5 && !strcmp(argv[1], "seek"))
		return cmd_seek(argv[2], atoll(argv[3]), argv[4]);
	if (argc >= 3 && !strcmp(argv[1], "check"))
		return cmd_check(argv[2]);
	if (argc >= 6 && !strcmp(argv[1], "fuzz"))
		return cmd_fuzz(argv[2], atol(argv[3]), (unsigned)atol(argv[4]), argv[5]);
	fprintf(stderr, "usage: mp4_test remux IN OUT | seek IN MS OUT | check FILE | fuzz IN N SEED DIR\n");
	return 2;
}
