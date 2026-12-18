/*
 * m2vplay: feed a raw MPEG-2 elementary stream to the ALi VE through /dev/alive.
 *
 * The hardware decodes slices; this process parses sequence/picture headers,
 * the quantiser matrices and the picture coding extension, then hands each
 * picture to ALI_VE_IOCDECODE.  No display layer is programmed yet: the test
 * reports decoded macroblocks and errors from ALI_VE_IOCSTATUS.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

#include "ali-ve.h"
#include "ali-vpo.h"
#include "disp.h"
#include "ring.h"


int avc_play(int fd);
int avc_refill(size_t *at, size_t *pic_at, size_t *pic_end, int pending);

#define ES_WIN	(1 << 20)	/* sliding window for both codecs: one contiguous 1 MiB block (order 8), mmap'ed so that the
				   size is exact: malloc() adds a header, which makes the no-MMU allocator ask for order 9 */
#define ES_NEED	(1 << 18)	/* keep 256 KiB ahead; the pending picture (largest seen in the TS corpus: 499 KB) is kept too */
#define ES_WHOLE_MAX (24 << 20)	/* the H.264 path takes the whole file; the box has 35 MB */

uint8_t *es;			/* shared sliding window: both MPEG-2 and H.264 stream from it */
size_t es_len;
FILE *es_fp;
int es_eof;

struct bits {
	const uint8_t *p;
	unsigned int at;
};

static unsigned int get(struct bits *b, int n)
{
	unsigned int v = 0;

	while (n-- > 0) {
		unsigned int bit = b->at & 7;

		v = v << 1 | ((b->p[b->at >> 3] >> (7 - bit)) & 1);
		b->at++;
	}
	return v;
}

struct seq {
	unsigned int w, h, mpeg2;
	unsigned int vbv;			/* vbv_buffer_size_value | ext << 10, units of 16 kbit */
	unsigned int rate;			/* frame_rate_code */
	uint8_t intra[64], nonintra[64];
};

struct pic {
	unsigned int type, temporal, full_pel[2], fcode[2][2];
	unsigned int dc_precision, structure, top_first, frame_pred, concealment;
	unsigned int q_scale_type, intra_vlc, alt_scan;
	unsigned int rff, progressive;
};

static struct seq seq;
static struct pic pic;

static void parse_sequence(const uint8_t *p)
{
	static const uint8_t def_intra[64] = {
		8, 16, 16, 19, 16, 19, 22, 22, 22, 22, 22, 22, 26, 24, 26, 27,
		27, 27, 26, 26, 26, 26, 27, 27, 27, 29, 29, 29, 34, 34, 34, 29,
		29, 29, 27, 27, 29, 29, 32, 32, 34, 34, 37, 38, 37, 35, 35, 34,
		35, 38, 38, 40, 40, 40, 48, 48, 46, 46, 56, 56, 58, 69, 69, 83,
	};
	struct bits b = { p, 0 };
	unsigned int i;

	seq.w = get(&b, 12);
	seq.h = get(&b, 12);
	get(&b, 4);					/* aspect */
	seq.rate = get(&b, 4);
	get(&b, 18);					/* bit rate */
	get(&b, 1);					/* marker */
	seq.vbv = get(&b, 10);				/* vbv_buffer_size_value */
	get(&b, 1);					/* constrained parameters */
	if (get(&b, 1))
		for (i = 0; i < 64; i++)
			seq.intra[i] = (uint8_t)get(&b, 8);
	else
		memcpy(seq.intra, def_intra, 64);
	if (get(&b, 1))
		for (i = 0; i < 64; i++)
			seq.nonintra[i] = (uint8_t)get(&b, 8);
	else
		memset(seq.nonintra, 16, 64);
	seq.mpeg2 = 0;
}

static void parse_sequence_ext(const uint8_t *p)
{
	struct bits b = { p, 0 };

	get(&b, 4);					/* extension id */
	get(&b, 8);					/* profile and level */
	get(&b, 1);				/* progressive sequence */
	get(&b, 2 + 2);					/* chroma format, horizontal size ext */
	seq.w |= get(&b, 2) << 12;
	seq.h |= get(&b, 2) << 12;
	get(&b, 12 + 1);				/* bit_rate_extension, marker */
	seq.vbv |= get(&b, 8) << 10;			/* vbv_buffer_size_extension */
	seq.mpeg2 = 1;
}

static void parse_quant_ext(const uint8_t *p)
{
	struct bits b = { p, 0 };
	unsigned int i;

	get(&b, 4);
	if (get(&b, 1))
		for (i = 0; i < 64; i++)
			seq.intra[i] = (uint8_t)get(&b, 8);
	if (get(&b, 1))
		for (i = 0; i < 64; i++)
			seq.nonintra[i] = (uint8_t)get(&b, 8);
}

static void parse_picture(const uint8_t *p)
{
	struct bits b = { p, 0 };

	pic.temporal = (unsigned int)get(&b, 10);
	pic.type = get(&b, 3);
	get(&b, 16);					/* vbv_delay */
	pic.full_pel[0] = pic.full_pel[1] = 0;
	pic.fcode[0][0] = pic.fcode[0][1] = pic.fcode[1][0] = pic.fcode[1][1] = 15;
	if (pic.type == 2 || pic.type == 3) {
		pic.full_pel[0] = get(&b, 1);
		pic.fcode[0][0] = pic.fcode[0][1] = get(&b, 3);
	}
	if (pic.type == 3) {
		pic.full_pel[1] = get(&b, 1);
		pic.fcode[1][0] = pic.fcode[1][1] = get(&b, 3);
	}
	pic.dc_precision = 0;
	pic.structure = 3;				/* frame picture */
	pic.top_first = 0;
	pic.frame_pred = 1;
	pic.concealment = pic.q_scale_type = pic.intra_vlc = pic.alt_scan = 0;
	pic.rff = 0;
	pic.progressive = 1;				/* MPEG-1 */
}

static void parse_picture_ext(const uint8_t *p)
{
	struct bits b = { p, 0 };

	get(&b, 4);					/* extension id */
	pic.fcode[0][0] = get(&b, 4);
	pic.fcode[0][1] = get(&b, 4);
	pic.fcode[1][0] = get(&b, 4);
	pic.fcode[1][1] = get(&b, 4);
	pic.dc_precision = get(&b, 2);
	pic.structure = get(&b, 2);
	pic.top_first = get(&b, 1);
	pic.frame_pred = get(&b, 1);
	pic.concealment = get(&b, 1);
	pic.q_scale_type = get(&b, 1);
	pic.intra_vlc = get(&b, 1);
	pic.alt_scan = get(&b, 1);
	pic.rff = get(&b, 1);
	get(&b, 1);					/* chroma_420_type */
	pic.progressive = get(&b, 1);
}

unsigned long us_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long)t.tv_sec * 1000000UL + (unsigned long)t.tv_nsec / 1000UL;
}

static size_t next_code(size_t from)
{
	size_t i;

	for (i = from; i + 3 < es_len; i++)
		if (es[i] == 0 && es[i + 1] == 0 && es[i + 2] == 1)
			return i;
	return es_len;
}


/* M2V_SERVE=port: test aid. Waits for one client, then sends every decoded frame store (luma + chroma tiles, as the
 * engine wrote them) right after the picture is decoded: header 8 x u32 { 'MPEG', n, recon, type, temporal, w, h,
 * structure }, then luma (aligned w x aligned h) and chroma (aligned w x (aligned h / 2 rounded to 16 rows)). */
static int g_srv = -1, g_mem = -1;
static struct ali_ve_pool g_pool;

static void srv_send(const void *p, size_t n)
{
	const uint8_t *b = p;

	while (g_srv >= 0 && n) {
		ssize_t r = send(g_srv, b, n, MSG_NOSIGNAL);

		if (r <= 0) {
			close(g_srv);
			g_srv = -1;
			return;
		}
		b += r;
		n -= (size_t)r;
	}
}

static void srv_open(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((unsigned short)atoi(getenv("M2V_SERVE"))) };
	int one = 1, l = socket(AF_INET, SOCK_STREAM, 0);

	setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof(a)) || listen(l, 1)) {
		perror("M2V_SERVE");
		return;
	}
	printf("m2vplay: serving on port %s\n", getenv("M2V_SERVE"));
	fflush(stdout);
	g_srv = accept(l, NULL, NULL);
	close(l);
	g_mem = open("/dev/mem", O_RDONLY);
}

static void srv_read(uint64_t at, size_t n)
{
	uint8_t buf[4096];

	for (size_t done = 0; done < n && g_srv >= 0;) {
		size_t k = n - done > sizeof(buf) ? sizeof(buf) : n - done;
		ssize_t r = pread(g_mem, buf, k, (off_t)(at + done));

		if (r <= 0) {
			memset(buf, 0, k);
			r = (ssize_t)k;
		}
		srv_send(buf, (size_t)r);
		done += (size_t)r;
	}
}

static void srv_picture(unsigned int n, unsigned int recon)
{
	unsigned int wa = (seq.w + 31) / 32 * 32, ha = (seq.h + 15) / 16 * 16;
	uint32_t h[8] = { 0x4745504D, n, recon, pic.type, pic.temporal, seq.w, seq.h, pic.structure };
	uint64_t base = g_pool.frames + (uint64_t)recon * 0x300000;

	if (g_srv < 0 || g_mem < 0)
		return;
	srv_send(h, sizeof(h));
	srv_read(base, (size_t)wa * ha);
	srv_read(base + 0x1FE000, (size_t)wa * (((ha / 2) + 15) / 16 * 16));
}


#define M2V_VBV_MIN	0x40000
#define M2V_VBV_MAX	0x12C000	/* MP@HL vbv_buffer_size 9 781 248 bit = 0x12A800 */
static unsigned int g_vbv;		/* VBV bytes allocated, 0 = ALI_VE_IOCALLOC not done yet */
static unsigned int g_nframes = 3;	/* frame slots: 3 to decode, 8 when pictures stay on screen / in the VPO queue */

/* ISO/IEC 13818-2 C.3: no coded picture is larger than the VBV buffer (vbv_buffer_size x 16384 bit).  Add the 4 KiB the
 * kernel keeps free behind a picture, round to 64 KiB and clamp; an unset field (0) gives the MP@HL size. */
static unsigned int m2v_vbv_for(unsigned int vbv16k)
{
	unsigned long bytes = vbv16k ? (unsigned long)vbv16k * 2048UL : 0x12A800UL;

	bytes = (bytes + 4096 + 0xFFFF) & ~0xFFFFUL;
	return bytes < M2V_VBV_MIN ? M2V_VBV_MIN : bytes > M2V_VBV_MAX ? M2V_VBV_MAX : (unsigned int)bytes;
}

/* the first picture: the sequence header is known, so the VBV can be sized from it (ring mode: the caller allocated
 * the whole VBV region and 8 slots before attaching the ring) */
static int m2v_alloc(int fd)
{
	static const uint16_t ticks[16] = { 0, 3754, 3750, 3600, 3003, 3000, 1800, 1502, 1500 };
	struct ali_ve_alloc a;

	if (seq.rate < 16 && ticks[seq.rate])
		disp_frame_ticks = ticks[seq.rate];
	if (es_ring) {
		g_vbv = ring_size();
		g_nframes = 8;
	} else {
		memset(&a, 0, sizeof(a));
		a.width = 1920; a.height = 1080;
		a.frames = g_nframes = disp_on ? 8 : 3;
		a.vbv_size = m2v_vbv_for(seq.vbv);
		if (ioctl(fd, ALI_VE_IOCALLOC, &a) < 0) {
			perror("ALI_VE_IOCALLOC");
			return -1;
		}
		g_vbv = a.vbv_size;
	}
	printf("m2vplay: %ux%u, vbv_buffer_size %u x 16 kbit, VBV 0x%x, %u frame slots\n", seq.w, seq.h, seq.vbv, g_vbv,
	       g_nframes);
	if (disp_on)
		disp_open(seq.w, seq.h, ALI_VPO_CODEC_MPEG2);
	if (getenv("M2V_SERVE")) {
		if (ioctl(fd, ALI_VE_IOCPOOL, &g_pool) < 0)
			perror("ALI_VE_IOCPOOL");
		srv_open();
	}
	return 0;
}

/* the picture being parsed: its pts (from the AU holding its picture start code) */
static int pic_has_pts;
static uint64_t pic_pts;

/* display order: B pictures go as soon as they are decoded, an anchor (I/P) when the next anchor is decoded */
struct shown { int slot; unsigned int flags, fields; int has_pts; uint64_t pts; };
static struct shown held_anchor = { -1, 0, 0, 0, 0 };
static struct shown cur_frame = { -1, 0, 0, 0, 0 };

static void show(const struct shown *f)
{
	if (f->slot >= 0)
		disp_show((unsigned int)f->slot, f->flags, f->fields, f->has_pts, f->pts);
}

static int engine_run(int fd, struct ali_ve_picture *p, size_t slices)
{
	if (!es_ring)
		return ioctl(fd, ALI_VE_IOCDECODE, p);
	/* ring: the picture is decoded where it lies in the VBV ring; one at a time, so read() returns this one */
	{
		struct ali_ve_submit sb;
		struct ali_ve_done d;
		static unsigned int seqno;
		int r;

		memset(&sb, 0, sizeof(sb));
		sb.seq = ++seqno;
		sb.codec = ALI_VE_CODEC_MPEG2;
		sb.recon = (uint8_t)p->recon;
		sb.fwd = (uint8_t)p->fwd;
		sb.bwd = (uint8_t)p->bwd;
		/* the engine fetches ahead: with VE_AVAIL ending at the start code after the picture it waits for data that
		 * never comes (mbs 0, then the 300 ms timeout).  Hand it 2 KiB more, as the file path's zero tail does: the
		 * start code after the picture (the next one's, already in the ring) still ends the decoding there. */
		sb.vbv_offset = (uint32_t)slices;
		sb.vbv_len = p->len + 2048;
		if (sb.vbv_offset + sb.vbv_len + 4 > g_vbv)
			sb.vbv_len = g_vbv - 4 - sb.vbv_offset;
		sb.header = p->header;
		sb.mbw = p->mbw;
		sb.mbh = p->mbh;
		memcpy(sb.intra, p->intra, 64);
		memcpy(sb.nonintra, p->nonintra, 64);
		while ((r = ioctl(fd, ALI_VE_IOCSUBMIT, &sb)) < 0 && errno == EBUSY)
			disp_reap(20);		/* the VPO still holds the slot: it comes back within a field */
		if (r < 0)
			return r;
		if (read(fd, &d, sizeof(d)) != sizeof(d))
			return -1;
		return 0;
	}
}

/* one picture = all its slices, one engine run (the engine walks the slices itself) */
static void decode_picture(int fd, struct ali_ve_picture *p, size_t slices, size_t endpos, unsigned int *n)
{
	struct ali_ve_status s;
	unsigned int mbw, mbh, lines, complete;
	unsigned long t0;
	int r;

	if (!g_vbv && m2v_alloc(fd))
		exit(1);
	p->len = (unsigned int)(endpos - slices);
	if (p->len > g_vbv - 4096) {
		fprintf(stderr, "m2vplay: picture %u is %u bytes, over the %u byte VBV: truncated\n", *n, p->len, g_vbv - 4096);
		p->len = g_vbv - 4096;
	}
	p->data = (uint64_t)(uintptr_t)(es + slices);
	lines = pic.structure == 3 ? seq.h : seq.h / 2;
	mbw = (seq.w + 15) >> 4;
	mbh = (lines + 15) >> 4;
	p->mbw = (uint16_t)mbw;
	p->mbh = (uint16_t)mbh;
	{
		/* two anchors (I/P) and the picture being decoded; with a display also the pictures on screen and queued
		 * there (disp_held).  A new anchor takes a free slot and the older anchor is dropped as a reference; P
		 * predicts from the newer anchor; B uses the older anchor forward and the newer one backward. */
		static int prev = -1, cur = -1, pend_slot = -1;
		static unsigned int pend_struct;	/* structure of a first field whose second field is still to come */
		int second = pic.structure != 3 && pend_slot >= 0 && pend_struct == 3 - pic.structure;
		int slot;

		if (second) {
			/* second field: same frame store as the first field; a P field may predict from the first field
			 * (this frame) or from the previous anchor; a B field as its first field */
			p->recon = (unsigned int)pend_slot;
			if (pic.type == 2) {
				/* measured: fwd = the previous anchor, bwd = this frame; the other way round is wrong */
				p->fwd = (unsigned int)(prev >= 0 ? prev : cur);
				p->bwd = (unsigned int)cur;
			} else if (pic.type == 3 && prev >= 0 && cur >= 0) {
				p->fwd = (unsigned int)prev;
				p->bwd = (unsigned int)cur;
			} else {
				p->fwd = p->bwd = (unsigned int)cur;
			}
			pend_slot = -1;
		} else if (pic.type == 3 && prev >= 0 && cur >= 0) {
			slot = disp_wait_free(g_nframes, 1u << prev | 1u << cur);
			p->recon = (unsigned int)slot;
			p->fwd = (unsigned int)prev;
			p->bwd = (unsigned int)cur;
			cur_frame.slot = slot;
		} else {
			slot = disp_wait_free(g_nframes, cur >= 0 ? 1u << cur : 0);
			p->recon = (unsigned int)slot;
			p->fwd = cur >= 0 ? (unsigned int)cur : (unsigned int)slot;
			p->bwd = p->fwd;
			prev = cur;
			cur = slot;
			cur_frame.slot = -2 - slot;	/* anchor: shown when the next anchor comes */
		}
		if (!second) {
			cur_frame.flags = pic.progressive ? ALI_VPO_PROGRESSIVE : pic.top_first ? 0 : ALI_VPO_BFF;
			cur_frame.fields = 2 + pic.rff;
			cur_frame.has_pts = pic_has_pts;
			cur_frame.pts = pic_pts;
			if (pic.structure != 3) {
				pend_slot = (int)p->recon;
				pend_struct = pic.structure;
			}
		}
		complete = pic.structure == 3 || second;
	}
	p->header = (uint32_t)pic.full_pel[1] | (uint32_t)pic.full_pel[0] << 1 |
		(uint32_t)pic.alt_scan << 2 | (uint32_t)pic.intra_vlc << 3 |
		(uint32_t)pic.q_scale_type << 4 | (uint32_t)pic.concealment << 5 |
		(uint32_t)pic.frame_pred << 6 | (uint32_t)pic.top_first << 7 |
		(uint32_t)pic.structure << 8 | (uint32_t)pic.dc_precision << 10 |
		(uint32_t)pic.fcode[1][1] << 12 | (uint32_t)pic.fcode[1][0] << 16 |
		(uint32_t)pic.fcode[0][1] << 20 | (uint32_t)pic.fcode[0][0] << 24 |
		(uint32_t)(pic.type & 7) << 28;
	memcpy(p->intra, seq.intra, 64);
	memcpy(p->nonintra, seq.nonintra, 64);
	t0 = us_now();
	r = engine_run(fd, p, slices);
	t0 = us_now() - t0;
	if (r < 0)
		perror(es_ring ? "ALI_VE_IOCSUBMIT" : "ALI_VE_IOCDECODE");
	else if (ioctl(fd, ALI_VE_IOCSTATUS, &s) < 0)
		perror("ALI_VE_IOCSTATUS");
	else if (!disp_sync || s.error || getenv("M2V_VERBOSE"))
		printf("pic %u: %ux%u type=%u recon=%u fwd=%u bwd=%u mbs=%u/%u error=%u status=%08x %lu us\n",
		       *n, seq.w, seq.h, pic.type, p->recon, p->fwd, p->bwd, s.mbs, mbw * mbh, s.error, s.status, t0);
	fflush(stdout);
	if (r >= 0)
		srv_picture(*n, p->recon);
	if (complete && disp_on) {
		if (cur_frame.slot <= -2) {		/* anchor: the previous anchor goes on screen now */
			struct shown a = cur_frame;

			a.slot = -2 - cur_frame.slot;
			show(&held_anchor);
			held_anchor = a;
		} else {
			show(&cur_frame);
		}
	}
	(*n)++;
	p->len = 0;
	if (getenv("M2V_MAX") && *n >= strtoul(getenv("M2V_MAX"), NULL, 0))
		exit(0);		/* stop after M2V_MAX pictures (the frames stay in the pool for inspection) */
}

/* top the window up from the file when fewer than ES_NEED bytes lie ahead of *at; everything before the oldest byte still
 * needed (the pending picture's first slice, or *at) is dropped and the two offsets are rebased.  Ring mode: the bytes
 * before it go back to the ring, the AUs that arrived are taken (offsets are ring offsets, nothing moves). */
static void es_refill(size_t *at, size_t *slices, int pending)
{
	size_t keep, want, n;

	if (es_ring) {
		ring_release(pending ? *slices : *at);
		return;
	}
	if (es_eof || es_len - *at >= ES_NEED)
		return;
	keep = pending ? *slices : *at;
	if (keep) {
		memmove(es, es + keep, es_len - keep);
		es_len -= keep;
		*at -= keep;
		if (pending)
			*slices -= keep;
	}
	want = ES_WIN - es_len;
	n = fread(es + es_len, 1, want, es_fp);
	es_len += n;
	if (n < want)
		es_eof = 1;
}

/* H.264 version: keep the pending picture (pic_at..pic_end), not just the current NAL, when compacting. */
int avc_refill(size_t *at, size_t *pic_at, size_t *pic_end, int pending)
{
	size_t keep, want, n;

	if (es_ring) {
		ring_release(pending ? *pic_at : *at);
		return 0;
	}
	if (es_eof || (es_len == ES_WIN && es_len - *at >= ES_NEED))
		return 0;
	keep = pending ? *pic_at : *at;
	if (keep > es_len)
		return -1;
	if (keep) {
		memmove(es, es + keep, es_len - keep);
		es_len -= keep;
		*at -= keep;
		if (pending) {
			*pic_at -= keep;
			*pic_end -= keep;
		}
	}
	want = ES_WIN - es_len;
	n = fread(es + es_len, 1, want, es_fp);
	es_len += n;
	if (n < want)
		es_eof = 1;
	if (getenv("AVC_STREAMDBG"))
		fprintf(stderr, "stream: at=%zu pic=%zu win=%zu file=%ld eof=%d\n",
			*at, *pic_at, es_len, ftell(es_fp), es_eof);
	return 0;
}

/* MPEG-1/2 video from the window (file) or the VBV ring */
int m2v_play(int fd)
{
	struct ali_ve_picture p;
	unsigned int n = 0;
	int pending = 0;
	size_t at = 0, slices = 0, end;

	memset(&p, 0, sizeof(p));
	for (;;) {
		unsigned int code;
		const uint8_t *hdr;

		es_refill(&at, &slices, pending);
		at = next_code(at);
		if (at + 3 >= es_len) {
			if (!es_ring || es_eof)
				break;
			if (es_seg_closed) {		/* the producer went back to the ring start */
				if (pending)
					decode_picture(fd, &p, slices, es_len, &n);
				pending = 0;
				if (ring_jump(&at))
					break;
			} else {
				ring_wait();
			}
			continue;
		}
		end = next_code(at + 3);
		if (end >= es_len && es_ring && !es_eof && !es_seg_closed) {
			ring_wait();			/* the unit is not complete yet */
			continue;
		}
		code = es[at + 3];
		hdr = es + at + 4;
		if (pending && !(code >= 1 && code <= 0xAF)) {	/* the picture's slices are complete */
			decode_picture(fd, &p, slices, at, &n);
			pending = 0;
		}
		if (code == 0xB3)
			parse_sequence(hdr);
		else if (code == 0xB5 && (hdr[0] >> 4) == 1)
			parse_sequence_ext(hdr);
		else if (code == 0xB5 && (hdr[0] >> 4) == 3)
			parse_quant_ext(hdr);
		else if (code == 0x00) {
			parse_picture(hdr);
			pic_has_pts = es_ring && ring_pts(at, &pic_pts);
		} else if (code == 0xB5 && (hdr[0] >> 4) == 8)
			parse_picture_ext(hdr);
		else if (code >= 1 && code <= 0xAF && seq.w && pic.type && !pending) {
			slices = at;
			pending = 1;
		}
		at = end;
	}
	if (pending)
		decode_picture(fd, &p, slices, es_len, &n);
	if (disp_on) {
		show(&held_anchor);
		held_anchor.slot = -1;
		disp_drain();
	}
	printf("m2vplay: %u pictures\n", n);
	return 0;
}

#ifndef M2V_LIBRARY
int main(int argc, char **argv)
{
	int h264 = 0, loops = 1, pass, opt;
	int fd;
	FILE *fp;

	while ((opt = getopt(argc, argv, "al:")) != -1) {
		if (opt == 'a')
			h264 = 1;
		else if (opt == 'l')
			loops = atoi(optarg);	/* 0 = forever, N > 0 = N passes */
		else {
			fprintf(stderr, "usage: %s [-a] [-l N] FILE.m2v|FILE.h264\n", argv[0]);
			return 2;
		}
	}
	if (argc - optind != 1) {
		fprintf(stderr, "usage: %s [-a] [-l N] FILE.m2v|FILE.h264\n", argv[0]);
		return 2;
	}
	disp_on = getenv("M2V_DISPLAY") != NULL;
	fp = fopen(argv[optind], "rb");
	if (!fp) {
		perror("fopen");
		return 1;
	}
	/* Both paths use one contiguous window: no-MMU cannot allocate a file-sized block. */
	es = mmap(NULL, ES_WIN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (es == MAP_FAILED) {
		perror("m2vplay: mmap ES window");
		return 1;
	}
	es_fp = fp;
	es_len = fread(es, 1, ES_WIN, fp);
	es_eof = es_len < ES_WIN;
	if (!es_len) {
		fprintf(stderr, "m2vplay: empty stream\n");
		return 1;
	}
	fd = open("/dev/alive", O_RDWR);
	if (fd < 0) {
		perror("open /dev/alive");
		return 1;
	}
	if (h264) {
		for (pass = 1; !loops || pass <= loops; pass++) {
			rewind(es_fp);
			es_len = fread(es, 1, ES_WIN, es_fp);
			es_eof = es_len < ES_WIN;
			if (avc_play(fd))
				return 1;
			printf("m2vplay: pass %d done\n", pass);
			if (loops && pass == loops)
				break;
			usleep(150000);		/* leave a window for telnet between passes */
		}
		return 0;
	}
	m2v_play(fd);
	ioctl(fd, ALI_VE_IOCFREE);
	close(fd);
	return 0;
}
#endif
