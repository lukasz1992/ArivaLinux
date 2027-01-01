/*
 * m2vplay: MPEG-1/2 video from the VBV ring to the ALi VE through /dev/alive.
 *
 * The hardware decodes slices; this code parses sequence/picture headers,
 * the quantiser matrices and the picture coding extension, then hands each
 * picture to ALI_VE_IOCSUBMIT where it lies in the ring.  With a display
 * (disp.c) the decoded frames are shown in display order.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "ali-ve.h"
#include "ali-vpo.h"
#include "disp.h"
#include "ring.h"
#include "vmem.h"
#include "info.h"
#include "bitread.h"
#include "state.h"


int avc_play(int fd);
size_t avc_keep(size_t keep);
int avc_refill(size_t *at, size_t *pic_at, size_t *pic_end, int pending);

uint8_t *es;			/* the stream window (the VBV ring, ring.c): both MPEG-2 and H.264 read from it */
size_t es_len;
int es_eof;

/* n bits; past the end zeros, and err set (bitread.h) */
static unsigned int get(struct bitrd *b, int n)
{
	return bitrd_get(b, n);
}

struct seq {
	unsigned int w, h, mpeg2;
	unsigned int vbv;			/* vbv_buffer_size_value | ext << 10, units of 16 kbit */
	unsigned int rate;			/* frame_rate_code */
	uint8_t intra[64], nonintra[64];
	/* only reported (m2v_info), never used to decode */
	unsigned int aspect;			/* aspect_ratio_information */
	unsigned int bit_rate;			/* bit_rate_value | bit_rate_extension << 18, units of 400 bit/s */
	unsigned int progressive_seq;		/* progressive_sequence (MPEG-1: 1) */
	unsigned int prof_level;		/* profile_and_level_indication, 0: MPEG-1 */
	unsigned int frext_n, frext_d;		/* frame_rate_extension_n, _d */
	int cp, tc, mc;				/* sequence_display_extension colour_description, -1: none */
	int fresh;				/* a sequence header since the last picture: m2v_info at the next one */
};

struct pic {
	unsigned int type, temporal, full_pel[2], fcode[2][2];
	unsigned int dc_precision, structure, top_first, frame_pred, concealment;
	unsigned int q_scale_type, intra_vlc, alt_scan;
	unsigned int rff, progressive;
};

static struct seq seq;
static struct pic pic;

/* a cut header (len too short) is not taken: what the one before set stays */
static void parse_sequence(const uint8_t *p, size_t len)
{
	static const uint8_t def_intra[64] = {
		8, 16, 16, 19, 16, 19, 22, 22, 22, 22, 22, 22, 26, 24, 26, 27,
		27, 27, 26, 26, 26, 26, 27, 27, 27, 29, 29, 29, 34, 34, 34, 29,
		29, 29, 27, 27, 29, 29, 32, 32, 34, 34, 37, 38, 37, 35, 35, 34,
		35, 38, 38, 40, 40, 40, 48, 48, 46, 46, 56, 56, 58, 69, 69, 83,
	};
	struct bitrd b = { p, len, 0, 0, 0 };
	struct seq old = seq;
	unsigned int i;

	seq.w = get(&b, 12);
	seq.h = get(&b, 12);
	seq.aspect = get(&b, 4);
	seq.rate = get(&b, 4);
	seq.bit_rate = get(&b, 18);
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
	/* what the extensions after it say (MPEG-1 has none) */
	seq.progressive_seq = 1;
	seq.prof_level = seq.frext_n = seq.frext_d = 0;
	seq.cp = seq.tc = seq.mc = -1;
	seq.fresh = 1;
	if (b.err)
		seq = old;
}

/* len: the bytes up to the next start code (only the fields m2v_info reports look at it) */
static void parse_sequence_ext(const uint8_t *p, size_t len)
{
	struct bitrd b = { p, len, 0, 0, 0 };
	struct seq old = seq;

	get(&b, 4);					/* extension id */
	seq.prof_level = get(&b, 8);			/* profile and level */
	seq.progressive_seq = get(&b, 1);		/* progressive sequence */
	get(&b, 2);					/* chroma format */
	seq.w |= get(&b, 2) << 12;			/* horizontal_size_extension */
	seq.h |= get(&b, 2) << 12;			/* vertical_size_extension */
	get(&b, 12 + 1);				/* bit_rate_extension, marker */
	seq.vbv |= get(&b, 8) << 10;			/* vbv_buffer_size_extension */
	seq.mpeg2 = 1;
	if (len >= 6) {
		/* the fields reported by m2v_info, read again from their places in 6.2.2.3 (from bit 19) */
		struct bitrd r = { p, len, 19, 0, 0 };

		seq.bit_rate |= get(&r, 12) << 18;	/* bit_rate_extension */
		get(&r, 1 + 8 + 1);			/* marker, vbv_buffer_size_extension, low_delay */
		seq.frext_n = get(&r, 2);
		seq.frext_d = get(&r, 5);
	}
	if (b.err)
		seq = old;
}

/* sequence_display_extension: only its colour_description is wanted (m2v_info) */
static void parse_sequence_display(const uint8_t *p, size_t len)
{
	struct bitrd b = { p, len, 0, 0, 0 };

	if (len < 4)
		return;
	get(&b, 4 + 3);					/* extension id, video_format */
	if (get(&b, 1)) {				/* colour_description */
		seq.cp = (int)get(&b, 8);
		seq.tc = (int)get(&b, 8);
		seq.mc = (int)get(&b, 8);
	}
}

static void parse_quant_ext(const uint8_t *p, size_t len)
{
	struct bitrd b = { p, len, 0, 0, 0 };
	struct seq old = seq;
	unsigned int i;

	get(&b, 4);
	if (get(&b, 1))
		for (i = 0; i < 64; i++)
			seq.intra[i] = (uint8_t)get(&b, 8);
	if (get(&b, 1))
		for (i = 0; i < 64; i++)
			seq.nonintra[i] = (uint8_t)get(&b, 8);
	if (b.err)
		seq = old;
}

/* a cut picture header: type 0, its slices are not decoded */
static void parse_picture(const uint8_t *p, size_t len)
{
	struct bitrd b = { p, len, 0, 0, 0 };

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
	if (b.err)
		pic.type = 0;
}

static void parse_picture_ext(const uint8_t *p, size_t len)
{
	struct bitrd b = { p, len, 0, 0, 0 };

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
	if (b.err)
		pic.type = 0;				/* (fields half set: the picture is not decoded) */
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


static unsigned int g_vbv;		/* VBV bytes in use, 0 = the first picture is still to come */
static unsigned int g_nframes;		/* frame slots given (vmem_frames) */
static unsigned int g_fw, g_fh;		/* the picture size they are for */

/* Table 6-3: the display aspect ratio of the sequence (1 = square samples: the picture's own); MPEG-1's pel aspect */
static unsigned int seq_dar_num(void)
{
	static const unsigned int mp2[5] = { 0, 0, 4, 16, 221 };

	if (seq.mpeg2)
		return seq.aspect == 1 ? seq.w : seq.aspect < 5 ? mp2[seq.aspect] : 0;
	return seq.aspect == 1 ? seq.w : seq.aspect == 3 || seq.aspect == 6 ? 16 : seq.aspect == 8 || seq.aspect == 12 ? 4 : 0;
}

static unsigned int seq_dar_den(void)
{
	static const unsigned int mp2[5] = { 0, 0, 3, 9, 100 };

	if (seq.mpeg2)
		return seq.aspect == 1 ? seq.h : seq.aspect < 5 ? mp2[seq.aspect] : 0;
	return seq.aspect == 1 ? seq.h : seq.aspect == 3 || seq.aspect == 6 ? 9 : seq.aspect == 8 || seq.aspect == 12 ? 3 : 0;
}

/* the picture being parsed: its pts (from the AU holding its picture start code) */
static int pic_has_pts;
static uint64_t pic_pts;

/* display order: B pictures go as soon as they are decoded, an anchor (I/P) when the next anchor is decoded */
struct shown { int slot; unsigned int flags, fields; int has_pts; uint64_t pts; };
static struct shown held_anchor = { -1, 0, 0, 0, 0 };
static struct shown cur_frame = { -1, 0, 0, 0, 0 };
/* the anchors' slots (older, newer) and a first field's slot whose second field is still to come (decode_picture) */
static int prev = -1, cur = -1, pend_slot = -1;

static unsigned int pend_struct;	/* structure of that first field */
static unsigned int pend_temporal;	/* its temporal_reference */

/* the frame fits a kernel frame slot as ve_mb_ok() checks it (128 x 72 MBs, 0x300000 bytes): the IOCSUBMIT of a
   bigger one fails, so its pictures are not decoded at all */
static int m2v_size_ok(void)
{
	unsigned int mbw = (seq.w + 31) >> 5 << 1, mbh = (seq.h + 15) >> 4;	/* (tiles 32 px wide: an even mbw) */

	return mbw && mbh && mbw <= 128 && mbh <= 72 &&
	       mbw * (((mbh + 1) / 2) + (((mbh + 1) / 2 + 1) / 2)) * 512 <= 0x300000;
}

static void show(const struct shown *f)
{
	if (f->slot >= 0)
		disp_show((unsigned int)f->slot, f->flags, f->fields, f->has_pts, f->pts);
}

/* the first picture and every other size after it: the frame slots.  The old ones' pictures are shown first, none of them
   is a reference any more (a new size starts with a sequence header and an I picture). */
static int m2v_alloc(int fd)
{
	static const uint16_t ticks[16] = { 0, 3754, 3750, 3600, 3003, 3000, 1800, 1502, 1500 };
	struct ali_ve_frames f;

	if (seq.rate < 16 && ticks[seq.rate])
		disp_frame_ticks = ticks[seq.rate];
	g_vbv = ring_size();
	if (disp_on && g_fw) {
		show(&held_anchor);
		disp_drain();
	}
	held_anchor.slot = cur_frame.slot = prev = cur = pend_slot = -1;
	g_fw = g_fh = 0;
	/* two anchors, the picture being decoded, up to three at the display (on screen, the deinterlacer's previous one,
	   queued) and two to decode ahead */
	if (vmem_frames(fd, ALI_VE_CODEC_MPEG2, seq.w, seq.h, 8, &f))
		return -1;
	g_fw = seq.w;
	g_fh = seq.h;
	g_nframes = f.frames;
	printf("m2vplay: %ux%u, vbv_buffer_size %u x 16 kbit, VBV 0x%x, %u frame slots\n", seq.w, seq.h, seq.vbv, g_vbv,
	       g_nframes);
	return 0;
}

/* pts sync: a B picture whose time has passed is not decoded (nothing predicts from it: the engine catches up) */
static unsigned int late_skips;
static int late_field = -1;	/* temporal_reference of a skipped first field: its second field goes too */

static int b_late(void)
{
	int64_t clk;

	if (!disp_on || !disp_sync || pic.type != 3) {
		late_field = -1;
		return 0;
	}
	if (late_field >= 0 && pic.structure != 3 && (int)pic.temporal == late_field) {
		late_field = -1;
		return 1;
	}
	late_field = -1;
	if (pend_slot >= 0 && pic.structure != 3 && pend_temporal == pic.temporal)
		return 0;		/* the second field of a decoded first one */
	if (!pic_has_pts || (clk = disp_clock()) < 0)
		return 0;
	/* a little late the display still shows it: skipping pays from a whole frame behind */
	if ((int64_t)(((pic_pts - (uint64_t)clk) & 0x1FFFFFFFFULL) << 31) >> 31 >= -(int64_t)disp_frame_ticks)
		return 0;
	late_field = pic.structure != 3 ? (int)pic.temporal : -1;
	late_skips++;
	return 1;
}

/* the picture is decoded where it lies in the VBV ring; one at a time, so read() returns this one */
static int engine_run(int fd, struct ali_ve_picture *p, size_t slices)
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
	 * never comes (mbs 0, then the 300 ms timeout).  Hand it 2 KiB more: the
	 * start code after the picture (the next one's, already in the ring) still ends the decoding there. */
	sb.vbv_offset = (uint32_t)slices;
	sb.vbv_len = p->len + 2048;
	if (sb.vbv_offset + 4 < g_vbv && sb.vbv_offset + sb.vbv_len + 4 > g_vbv)
		sb.vbv_len = g_vbv - 4 - sb.vbv_offset;
	sb.header = p->header;
	sb.mbw = p->mbw;
	sb.mbh = p->mbh;
	memcpy(sb.intra, p->intra, 64);
	memcpy(sb.nonintra, p->nonintra, 64);
	while ((r = ioctl(fd, ALI_VE_IOCSUBMIT, &sb)) < 0 && errno == EBUSY) {
		if (stop_req)
			return -1;
		disp_reap(20);		/* the VPO still holds the slot: it comes back within a field */
	}
	if (r < 0)
		return r;
	if (read(fd, &d, sizeof(d)) != sizeof(d))
		return -1;
	return 0;
}

/* one picture = all its slices, one engine run (the engine walks the slices itself) */
static void decode_picture(int fd, struct ali_ve_picture *p, size_t slices, size_t endpos, unsigned int *n)
{
	struct ali_ve_status s;
	unsigned int mbw, mbh, lines, complete;
	unsigned long t0;
	int r;

	if ((seq.w != g_fw || seq.h != g_fh) && m2v_alloc(fd)) {
		p->len = 0;
		return;				/* (reported; tried again with the next picture) */
	}
	if (disp_on)
		disp_open(seq.w, seq.h, ALI_VPO_CODEC_MPEG2, seq_dar_num(), seq_dar_den(), NULL);	/* (a new size in the stream: the layer follows) */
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
	if (b_late())
		return;
	{
		/* two anchors (I/P) and the picture being decoded; with a display also the pictures on screen and queued
		 * there (disp_held).  A new anchor takes a free slot and the older anchor is dropped as a reference; P
		 * predicts from the newer anchor; B uses the older anchor forward and the newer one backward. */
		int second = pic.structure != 3 && pend_slot >= 0 && pend_struct == 3 - pic.structure &&
			     pend_temporal == pic.temporal;	/* (both fields of a frame have its temporal_reference) */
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
			if (slot < 0)
				return;		/* stopped while it waited */
			p->recon = (unsigned int)slot;
			p->fwd = (unsigned int)prev;
			p->bwd = (unsigned int)cur;
			cur_frame.slot = slot;
		} else {
			slot = disp_wait_free(g_nframes, cur >= 0 ? 1u << cur : 0);
			if (slot < 0)
				return;		/* stopped while it waited */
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
			/* a frame picture ends any unpaired first field; a field becomes the first field (a same-parity
			   field after an unpaired one replaces it) */
			pend_slot = pic.structure != 3 ? (int)p->recon : -1;
			pend_struct = pic.structure;
			pend_temporal = pic.temporal;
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
		perror("ALI_VE_IOCSUBMIT");
	else if (ioctl(fd, ALI_VE_IOCSTATUS, &s) < 0)
		perror("ALI_VE_IOCSTATUS");
	else if (!disp_sync || s.error || getenv("M2V_VERBOSE"))
		printf("pic %u: %ux%u type=%u recon=%u fwd=%u bwd=%u mbs=%u/%u error=%u status=%08x %lu us\n",
		       *n, seq.w, seq.h, pic.type, p->recon, p->fwd, p->bwd, s.mbs, mbw * mbh, s.error, s.status, t0);
	fflush(stdout);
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

/* the bytes before the oldest one still needed (the pending picture's first slice, or *at) go back to the ring, the AUs
 * that arrived are taken (offsets are ring offsets, nothing moves) */
static void es_refill(size_t *at, size_t *slices, int pending)
{
	ring_release(pending ? *slices : *at);
}

/* H.264 version: keep the pending picture (pic_at..pic_end), not just the current NAL */
int avc_refill(size_t *at, size_t *pic_at, size_t *pic_end, int pending)
{
	(void)pic_end;
	ring_release(avc_keep(pending ? *pic_at : *at));
	return 0;
}

/* the sequence header as the daemon's "event info video" reports it (core/info.h); a picture size the engine does not
   take (m2v_size_ok) is not reported, as its pictures are not decoded */
static void m2v_info(void)
{
	/* frame_rate_code 1..8 (Table 6-4) as a fraction */
	static const uint16_t fr_num[9] = { 0, 24000, 24, 25, 30000, 30, 50, 60000, 60 };
	static const uint16_t fr_den[9] = { 0, 1001, 1, 1, 1001, 1, 1, 1001, 1 };
	struct info_video v = { .codec = seq.mpeg2 ? "mpeg2" : "mpeg1", .cp = seq.cp, .tc = seq.tc, .mc = seq.mc,
				.range = -1, .fps_src = "none" };
	unsigned int pl = seq.prof_level, lvl = pl & 15;

	if (!seq.w || !seq.h || !m2v_size_ok())
		return;
	v.w = seq.w;
	v.h = seq.h;
	v.coded_w = (seq.w + 15) / 16 * 16;
	v.coded_h = seq.progressive_seq ? (seq.h + 15) / 16 * 16 : (seq.h + 31) / 32 * 32;	/* (6.3.3: fields) */
	if (seq.rate >= 1 && seq.rate <= 8) {
		v.fps_num = (uint32_t)fr_num[seq.rate] * (seq.frext_n + 1);
		v.fps_den = (uint32_t)fr_den[seq.rate] * (seq.frext_d + 1);
		v.fps_src = "code";
	}
	v.scan = seq.progressive_seq ? "progressive" : "interlaced";
	if (seq.mpeg2) {			/* Table 6-3: display aspect ratio, 1 = square samples */
		if (seq.aspect == 1)
			v.sar_w = v.sar_h = 1;
		else if (seq.aspect == 2)
			v.dar_w = 4, v.dar_h = 3;
		else if (seq.aspect == 3)
			v.dar_w = 16, v.dar_h = 9;
		else if (seq.aspect == 4)
			v.dar_w = 221, v.dar_h = 100;
	} else {				/* ISO/IEC 11172-2 2.4.3.2: pel_aspect_ratio */
		if (seq.aspect == 1)
			v.sar_w = v.sar_h = 1;
		else if (seq.aspect == 3 || seq.aspect == 6)	/* 0.7031 (625 lines), 0.8437 (525 lines): 16:9 */
			v.dar_w = 16, v.dar_h = 9;
		else if (seq.aspect == 8 || seq.aspect == 12)	/* 0.9157 (625), 1.0950 (525): 4:3 */
			v.dar_w = 4, v.dar_h = 3;
	}
	/* bit_rate in 400 bit/s; MPEG-1's 0x3FFFF is a variable rate */
	if (seq.bit_rate && (seq.mpeg2 || seq.bit_rate != 0x3FFFF))
		v.kbps_max = (uint32_t)((uint64_t)seq.bit_rate * 400 / 1000);
	if (seq.mpeg2 && !(pl & 0x80)) {	/* Table 8-2, 8-3 */
		unsigned int prof = pl >> 4 & 7;

		v.profile = prof == 1 ? "high" : prof == 2 ? "spatial" : prof == 3 ? "snr" : prof == 4 ? "main" :
			    prof == 5 ? "simple" : NULL;
		v.level = lvl == 4 ? "high" : lvl == 6 ? "high1440" : lvl == 8 ? "main" : lvl == 10 ? "low" : NULL;
	} else if (seq.mpeg2 && (pl == 0x82 || pl == 0x85)) {	/* 4:2:2 profile (Table 8-1 escape) */
		v.profile = "422";
		v.level = pl == 0x82 ? "high" : "main";
	}
	if (v.fps_num && v.fps_den) {	/* known before the first picture: the television may change over now */
		FILE *o = fopen("/tmp/video.fps", "w");

		if (o) {
			fprintf(o, "%u\n", (unsigned)((uint64_t)v.fps_num * 100 / v.fps_den));
			fclose(o);
		}
	}
	info_video(&v);
}

/* a new source: nothing of the one before (a new process had none of it either) */
void m2v_reset(void)
{
	memset(&seq, 0, sizeof(seq));
	memset(&pic, 0, sizeof(pic));
}

/* a sequence, extension or picture header (code 0xB3, 0xB5, 0x00) at hdr, len bytes up to the next start code; the
   first picture after a sequence header reports it (m2v_info).  m2v_play's parser; also the host parser test's */
void m2v_header(unsigned int code, const uint8_t *hdr, size_t len)
{
	if (code == 0xB5 && !len)
		return;
	if (code == 0xB3)
		parse_sequence(hdr, len);
	else if (code == 0xB5 && (hdr[0] >> 4) == 1)
		parse_sequence_ext(hdr, len);
	else if (code == 0xB5 && (hdr[0] >> 4) == 2)
		parse_sequence_display(hdr, len);
	else if (code == 0xB5 && (hdr[0] >> 4) == 3)
		parse_quant_ext(hdr, len);
	else if (code == 0x00) {
		if (seq.fresh) {
			seq.fresh = 0;
			m2v_info();
		}
		parse_picture(hdr, len);
	} else if (code == 0xB5 && (hdr[0] >> 4) == 8)
		parse_picture_ext(hdr, len);
}

/* MPEG-1/2 video from the VBV ring */
int m2v_play(int fd)
{
	struct ali_ve_picture p;
	unsigned int n = 0;
	int pending = 0;
	size_t at = 0, slices = 0, end;

	memset(&p, 0, sizeof(p));
	m2v_reset();
	g_vbv = g_nframes = g_fw = g_fh = 0;
	prev = cur = pend_slot = late_field = -1;
	late_skips = 0;
	pend_struct = 0;
	held_anchor.slot = cur_frame.slot = -1;
	pic_has_pts = 0;
	for (;;) {
		unsigned int code;
		const uint8_t *hdr;

		es_refill(&at, &slices, pending);
		at = next_code(at);
		if (at + 3 >= es_len) {
			if (es_eof)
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
		if (end >= es_len && !es_eof && !es_seg_closed) {
			ring_wait();			/* the unit is not complete yet */
			continue;
		}
		code = es[at + 3];
		hdr = es + at + 4;
		if (pending && !(code >= 1 && code <= 0xAF)) {	/* the picture's slices are complete */
			decode_picture(fd, &p, slices, at, &n);
			pending = 0;
		}
		if (code == 0xB3 || code == 0xB5 || code == 0x00) {
			m2v_header(code, hdr, end > at + 4 ? end - at - 4 : 0);
			if (code == 0x00)
				pic_has_pts = ring_pts(at, &pic_pts);
		} else if (code >= 1 && code <= 0xAF && seq.w && pic.type && !pending && m2v_size_ok()) {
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
	printf("m2vplay: %u pictures", n);
	if (late_skips)
		printf(", %u late B pictures skipped", late_skips);
	printf("\n");
	return 0;
}
