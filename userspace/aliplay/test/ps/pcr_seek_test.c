/* pcr_seek_test.c: regression test.  A PCR can be pending (decided, not yet written) when a seek comes: the read
   returned early, after a PSI, with the buffer nearly full.  The first PCR after the seek must be at the new position;
   a stale one (the old position) pinned the PCR for seconds (the never-decreasing rule).  Includes ps.c so that the
   pending state can be seen.  Usage: pcr_seek_test FILE.vob   (exit 0: pass) */
#include "../../sources/ps.c"
#include <fcntl.h>
#include <stdio.h>

const char *tsrc_err;		/* tsrc.c is not linked: only the one constructor is used */

static uint64_t pcr_of(const uint8_t *p)
{
	return (uint64_t)p[6] << 25 | (uint64_t)p[7] << 17 | (uint64_t)p[8] << 9 | (uint64_t)p[9] << 1 | p[10] >> 7;
}

int main(int argc, char **argv)
{
	static const int64_t target = 5000;	/* ms */
	int fd, seeks = 0, bad = 0;
	struct tsrc *src;
	struct ps *s;
	uint8_t buf[4096];

	if (argc != 2)
		return 2;
	fd = open(argv[1], O_RDONLY);
	src = fd >= 0 ? tsrc_ps_open(fd) : NULL;
	if (!src) {
		printf("FAIL cannot open %s\n", argv[1]);
		return 1;
	}
	s = (struct ps *)src;
	for (long i = 0; i < 200000 && seeks < 3; i++) {
		int checked = 0;

		if (src->ops->read(src, buf, 2100) <= 0)
			break;
		if (!s->pend_pcr)
			continue;
		/* a PCR is pending now: seek, and the first PCR written after the seek must be near the new position */
		if (src->ops->seek(src, target + seeks * 1000) < 0) {
			printf("FAIL seek to %lld ms refused\n", (long long)(target + seeks * 1000));
			bad++;
			break;
		}
		for (int r = 0; r < 400 && !checked; r++) {
			ssize_t n = src->ops->read(src, buf, 2100);

			if (n <= 0)
				break;
			for (ssize_t k = 0; k + 188 <= n && !checked; k += 188) {
				uint64_t p;

				if (buf[k] != 0x47 || buf[k + 1] != 0x01 || buf[k + 2] != 0x03 || !(buf[k + 3] & 0x20) || !(buf[k + 5] & 0x10))
					continue;
				p = pcr_of(buf + k);
				/* the PCR leads the data by 0.5 s: media time ms is PCR 90000 + ms * 90 - 45000, +- 1 s */
				{
					int64_t expect = 90000 + (target + seeks * 1000) * 90 - 45000;
					int64_t d = (int64_t)((p - (uint64_t)expect) & 0x1ffffffffULL);

					if (d >= 1LL << 32)
						d -= 1LL << 33;

					checked = 1;
					if (d < -90000 || d > 90000) {
						printf("FAIL first PCR after the seek to %lld ms is %llu (expected near %lld)\n",
						       (long long)(target + seeks * 1000), (unsigned long long)p, (long long)expect);
						bad++;
					}
				}
			}
		}
		if (!checked) {
			printf("FAIL no PCR after the seek\n");
			bad++;
		}
		seeks++;
	}
	if (!seeks) {
		printf("FAIL no PCR was pending at a read boundary (the test needs a PES with PSI and PCR)\n");
		bad++;
	}
	if (!bad)
		printf("PASS PCR after a seek with a PCR pending: at the new position (%d seeks)\n", seeks);
	return bad ? 1 : 0;
}
