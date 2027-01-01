/* lgdec.c: see lgdec.h.  The tokens of the picture are read row by row and written straight into out. */
#include <stddef.h>
#include "lgdec.h"

int lg_decode(const uint8_t *file, int len, int small, uint8_t *out, int stride)
{
	int n, i, fw, fh;
	unsigned long off;
	const uint8_t *e = NULL;
	if (!file || !out || len < 4 || (small != 0 && small != 1) || stride <= 0) return 0;
	if (file[0] != 'L' || file[1] != 'G' || file[2] != 2) return 0;
	n = file[3];
	if ((n != 1 && n != 2) || len < 4 + 7 * n) return 0;
	fw = small ? 80 : 160; fh = small ? 60 : 120;
	if (stride < fw) return 0;
	/* entries in order: the data of entry i starts after the data of the entries before it */
	off = 4 + 7 * (unsigned long)n;
	for (i = 0; i < n; i++) {
		const uint8_t *q = file + 4 + 7 * i;
		unsigned long plen = (unsigned long)q[5] | (unsigned long)q[6] << 8;
		if (q[0] == (uint8_t)small) { e = q; break; }
		if (q[0] > 1) return 0;
		off += plen;
	}
	if (!e) return 0;
	{
		unsigned long plen = (unsigned long)e[5] | (unsigned long)e[6] << 8;
		int x0 = e[1], y0 = e[2], w = e[3], h = e[4], cx = 0, cy = 0;
		unsigned long pos = 0, total, p = off;
		if (w < 1 || h < 1 || x0 + w > fw || y0 + h > fh) return 0;
		if (off + plen > (unsigned long)len) return 0;
		total = (unsigned long)w * (unsigned long)h;
		while (pos < total) {
			unsigned t, run, k;
			if (p >= off + plen) return 0;
			t = file[p++];
			run = (t & 15) + 1;
			if (run > total - pos) return 0;
			for (k = 0; k < run; k++) {
				out[(y0 + cy) * stride + x0 + cx] = (uint8_t)(t >> 4);
				if (++cx == w) { cx = 0; cy++; }
			}
			pos += run;
		}
		return p == off + plen ? 1 : 0;	/* the data is exactly the tokens */
	}
}
