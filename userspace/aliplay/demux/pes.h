#ifndef ALIPLAY_DEMUX_PES_H
#define ALIPLAY_DEMUX_PES_H

#include <stddef.h>
#include <stdint.h>

/* scans in[in_len] for audio PES packets: their payload goes to es_buf[] (es_n: its fill, es_sz its size),
   the pts of the first PES that has one in *pts (and the byte it starts at in *pts_at).  Returns the bytes of
   in[] used; the rest is a partial PES, or (*full = 1) a whole one es_buf has no room for yet. */
size_t pes_scan(const uint8_t *in, size_t in_len, uint8_t *es_buf, size_t *es_n, size_t es_sz,
		uint64_t *pts, size_t *pts_at, unsigned long *bad_pes, int *full);
uint64_t pes_ts(const uint8_t *p);
/* the first / the last time stamp in in[n]; 0: there is none */
int pes_first(const uint8_t *in, size_t n, uint64_t *pts);
int pes_newest(const uint8_t *in, size_t n, uint64_t *pts);

#endif
