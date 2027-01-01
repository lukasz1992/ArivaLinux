/* AVC (H.264) Annex-B parser for the ALi VE, HW version 2 (C3503D).
 * Builds register writes consumed by ALI_VE_IOCAVC.  Scope: 4:2:0, 8 bit,
 * progressive, IDR pictures (a -g 1 test stream); P/B and DPB are TODO.
 */
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>

#include "ali-ve.h"
#include "ali-vpo.h"
#include "disp.h"
#include "ring.h"
#include "pages.h"
#include "vmem.h"
#include "avc_dpb.h"
#include "hwdbg.h"
#include "bitread.h"
#include "state.h"
#include "info.h"
unsigned long us_now(void);
extern uint8_t *es;
extern size_t es_len;
extern int es_eof;
int avc_refill(size_t *at, size_t *pic_at, size_t *pic_end, int pending);

static struct avc_dpb g_dpb;

/*
 * The next picture is parsed while the engine decodes (ALI_VE_IOCSUBMIT): the picture is submitted, then the one
 * before it is waited for, so the engine goes on with the new one at once and the CPU has its whole time for the one
 * after.  A submitted picture keeps its frame store and its bytes in the ring, and it is not shown before it is done:
 * outputs of the DPB wait in out[].  1080p50 needs this: 18.5 ms in the engine and some 3 ms of CPU, 20 ms to do both.
 */
#define PIPE_OUT	20
static struct {
	int fd, n, nout, err, off;
	uint32_t seq;
	struct {
		int slot;
		size_t at;		/* the picture's first byte in the ring window */
	} q[2];
	struct avc_dpb_out out[PIPE_OUT];
} g_pipe;

/* application-level counters (printed at the end of a stream and on failure) */
static struct {
	unsigned long pictures, runs, records;
	unsigned long engine_us, wall_us;
	unsigned long es_bytes, slots;
	unsigned long over, max_us;	/* pictures the engine took more than 20 ms for (1080p50), the longest */
} g_app;

/* the engine time of the pictures in steps of 1 ms: g_hist[n] counts n..n+1 ms, the last one all the longer ones */
#define HIST_N	64
static unsigned long g_hist[HIST_N];

static void hist_add(unsigned long us)
{
	g_hist[us / 1000 < HIST_N - 1 ? us / 1000 : HIST_N - 1]++;
}

static void hist_print(void)
{
	printf("stats: engine ms:pictures");
	for (unsigned int i = 0; i < HIST_N; i++)
		if (g_hist[i])
			printf(" %u:%lu", i, g_hist[i]);
	printf("\n");
}

static void dump_app_stats(void)
{
	struct avc_dpb_stats ds;

	avc_dpb_get_stats(&g_dpb, &ds);
	printf("stats: pictures=%lu runs=%lu records=%lu engine=%lums wall=%lums es=%luB slots=%lu\n",
	       g_app.pictures, g_app.runs, g_app.records, g_app.engine_us / 1000, g_app.wall_us / 1000,
	       g_app.es_bytes, g_app.slots);
	printf("stats: engine over 20 ms: %lu of %lu pictures, longest %lu us\n", g_app.over, g_app.pictures, g_app.max_us);
	hist_print();
	printf("stats: dpb alloc %lu/%lu ok/fail, free %lu, store %lu (direct %lu bump %lu fail %lu), "
	       "bump %lu/%lu ok/fail, enqueue %lu (overflow %lu), slide %lu (unmark %lu), output %lu\n",
	       ds.alloc_ok, ds.alloc_fail, ds.free_calls, ds.store_calls, ds.store_direct, ds.store_bump,
	       ds.store_fail, ds.bump_ok, ds.bump_fail, ds.enqueue_calls, ds.enqueue_overflow,
	       ds.slide_calls, ds.slide_unmarks, ds.output_pops);
	disp_print_status();
	fflush(stdout);
}

#define MAX_W	512
#define VBV_MAX		0x12C000	/* the NAL size limit until the first picture sets the decoder up (MPEG-2 MP@HL VBV, 0x12A800) */
/* after a DPB failure (lost pictures) decoding starts again at a random access point: broadcast H.264 often has no IDR
 * at all, only I pictures with a recovery point SEI, so 1 = wait for an IDR or a reference I picture, 2 = skip the
 * leading B pictures after it (open GOP: they reference the GOP before) until the first P */
static int g_wait_idr;
static int g_skip_pic;			/* the picture being parsed is skipped (decided on its first slice) */
static int g_late_field = -1;		/* frame_num of a skipped late first field: its second field goes too */
/*
 * An engine that needs most of a picture's time (1080p50: 19 ms of 20) keeps no reserve: after a run of slow pictures
 * all the following ones come late and the display drops them.  Then a single non-reference picture (nothing is
 * predicted from it; the picture before it stays on screen) is skipped whenever the reserve gets low, so that the others
 * are in time.  "Most of the time" is decided from the engine time and the pts of LEAN_WIN pictures, again for every
 * window; pictures with time to spare are never skipped this way.
 */
#define LEAN_WIN	64
static struct {
	int tight, have;
	unsigned int pics, decoded, skips;
	unsigned long us;
	uint64_t top, from;		/* the highest pts so far, and at the start of the window */
} g_lean;
static unsigned int g_late_skips;	/* non-reference pictures skipped because their time had passed */

/* the header fields of the last slice that tell where a new picture begins (7.4.1.2.4) */
static struct {
	int valid;
	unsigned int frame_num, pps_id, field_pic, bottom, ref, idr, idr_pic_id, poc_lsb;
	int delta_poc_bottom, delta_poc[2];
} g_prev;

/* pts sync: a non-reference picture whose time has already passed is not decoded (the engine catches up).  With a tight
 * engine and a progressive picture: already when less than two picture times are left, as decoding it and the one in the
 * engine take about that long */
static int picture_late(size_t at, int progressive)
{
	uint64_t pts;
	int64_t clk;

	if (!es_ring || !disp_sync || !ring_pts(at, &pts) || (clk = disp_clock()) < 0)
		return 0;
	/* decoding is paced by the frame stores, so a picture is often decoded just as it falls due: a little late the
	 * display still shows it (one field later); skipping it only pays once it is a whole frame behind */
	{
		int64_t ahead = (int64_t)(((pts - (uint64_t)clk) & 0x1FFFFFFFFULL) << 31) >> 31;

		if (ahead < -(int64_t)disp_frame_ticks) {
			g_late_skips++;
			return 1;
		}
		/* (a held clock stands still: nothing runs out, and the first pictures are not thrown away) */
		if (progressive && g_lean.tight && !disp_clock_held && ahead < 2 * (int64_t)disp_frame_ticks) {
			g_lean.skips++;
			return 1;
		}
		return 0;
	}
}
/* a progressive picture starts at at */
static void lean_picture(size_t at)
{
	uint64_t pts, span;

	if (!access("/tmp/avc-all", F_OK) || !es_ring || !disp_sync || !ring_pts(at, &pts))
		return;
	if (!g_lean.have || (((pts - g_lean.top) & 0x1FFFFFFFFULL) < 90000 && pts != g_lean.top))
		g_lean.top = pts;
	if (!g_lean.have) {
		g_lean.have = 1;
		g_lean.from = pts;
	}
	if (++g_lean.pics <= LEAN_WIN)
		return;
	span = (g_lean.top - g_lean.from) & 0x1FFFFFFFFULL;
	/* the time of a picture in us: span / LEAN_WIN * 100 / 9; more than 9/10 of it is tight */
	if (g_lean.decoded >= LEAN_WIN / 2 && span > LEAN_WIN * 1000 && span < LEAN_WIN * 2500) {
		int tight = g_lean.us / g_lean.decoded > span * 10 / LEAN_WIN;

		if (tight != g_lean.tight)
			printf("avc: engine %lu us of %lu a picture: non-reference pictures %s\n", g_lean.us / g_lean.decoded,
			       (unsigned long)(span * 100 / 9 / LEAN_WIN),
			       tight ? "skipped when the reserve is low" : "all decoded again");
		g_lean.tight = tight;
	}
	g_lean.pics = g_lean.decoded = 0;
	g_lean.us = 0;
	g_lean.from = g_lean.top;
}
static unsigned int g_pic_off;		/* VBV offset of the picture being decoded (ring mode; 0: copied to the VBV start) */
static uint64_t g_pts[64];		/* pts of decoded picture n at [n % 64], for the display */
static uint8_t g_has_pts[64];
static int8_t g_pic_struct[64];		/* pic_struct (SEI pic_timing, D.2.3) of decoded picture n at [n % 64], -1: none */
static int g_sei_pic_struct = -1;	/* the last pic_timing's pic_struct, for the picture that follows it */
static int g_maf;			/* the picture being built: the engine writes motion data for the deinterlacer */
static uint64_t g_pes_id, g_pes_pts, g_pes_au[64];	/* the AU record whose pts was last handed to a picture (g_pes_au[n]: that of picture n) */
static unsigned int g_pes_frames;	/* frames started since then */
static int g_pes_valid;
static unsigned int g_vbv = VBV_MAX;	/* VBV bytes in use: VBV_MAX until the SPS is known, then the ring's size */


/* more_rbsp_data(): is there another syntax element before the rbsp_stop_one_bit (the last 1 bit of the payload)? */
static int more_rbsp_data(const struct bitrd *b)
{
	size_t last = b->len;

	while (last && !b->p[last - 1])
		last--;
	if (!last)
		return 0;
	{
		unsigned int v = b->p[last - 1];
		size_t stop = (last - 1) * 8 + 7;

		while (!(v & 1)) {
			v >>= 1;
			stop--;
		}
		return b->bit < stop;
	}
}

static unsigned int u(struct bitrd *b, int n)
{
	return bitrd_get(b, n);
}

static unsigned int ue(struct bitrd *b)
{
	unsigned int z = 0;

	while (u(b, 1) == 0 && z < 32)
		z++;
	if (z >= 32) {
		b->bad = 1;
		return ~0u;		/* not a valid code (or past the data): too big for every range check */
	}
	return z ? ((1u << z) - 1) + u(b, (int)z) : 0;
}

static int se(struct bitrd *b)
{
	unsigned int v = ue(b);

	return (v & 1) ? (int)((v + 1) / 2) : -(int)(v / 2);
}

/* the picture sizes the engine and the kernel take (ali-ve ve_mb_ok: 128 x 72 MBs) */
#define AVC_MAX_MBW	128u
#define AVC_MAX_MBH	72u
#define AVC_FRAME_SLOT 0x300000U	/* the kernel's ALI_FRAME_SIZE: the largest store the kernel gives (1920x1088) */

/* one frame store: luma, then chroma, in the engine's tiles (rows = MB rows of the frame) */
static unsigned int store_bytes(unsigned int mbw, unsigned int rows)
{
	return mbw * ((rows + 1) / 2) * 512 + mbw * (((rows + 1) / 2 + 1) / 2) * 512;
}

struct sps {
	unsigned int w, h, mbw, mbh, frame_mbs_only, mbaff, direct8x8, chroma, level;
	unsigned int log2_frame, log2_poc, poc_type;
	struct avc_dpb_sps d;		/* what the DPB needs */
	int has_matrix;			/* seq_scaling_matrix_present_flag */
	uint8_t sl[8][64];		/* effective scaling lists (zig-zag order, after fall-back rule A) */
	/* only reported (avc_info), never used to decode: the last member, left out when a repeated SPS is compared
	   (avc_play), so a change here does not set the decoder up again */
	struct {
		unsigned int profile, crop_l, crop_r, crop_t, crop_b;
		unsigned int aspect_idc, sar_w, sar_h;	/* aspect_idc 0: no aspect_ratio_info */
		int range, cp, tc, mc;			/* -1: not signalled */
		uint32_t nuit, time_scale;		/* timing_info, 0: none */
		uint32_t kbps;				/* the HRD's largest bit_rate, 0: no HRD */
		/* for the pic_timing SEI: CpbDpbDelaysPresentFlag and its field sizes, pic_struct_present_flag */
		unsigned int hrd, cpb_len, dpb_len, pic_struct_present;
	} vi;
};

struct pps {
	unsigned int sps, entropy, bottom_poc, l0, l1, wp, bipred, qp, chroma_off, chroma_off2;
	unsigned int deblock, constrained, redundant, t8x8;
	int pic_matrix;			/* pic_scaling_matrix_present_flag */
	unsigned int present;		/* the lists the PPS carries (bit i: list i), in sl; the others follow the active
					   SPS when a picture is decoded (pps_lists) */
	uint8_t sl[8][64];		/* zig-zag order */
};

struct slice {
	unsigned int type, first_mb, frame_num, deblock, data_bit, direct_spatial, field_pic, bottom, ovr, ovr_l0, ovr_l1;
	int qp, alpha, beta;
	unsigned int weighted, redundant, pps_id;
	struct {			/* pred_weight_table */
		unsigned int ldenom, cdenom;
		struct { int lf, lw, lo, cf, cw[2], co[2]; } e[2][32];
	} wt;
	struct avc_dpb_slice d;		/* DPB view of the header (POC, reference lists, marking) */
};

/* the frame fits a kernel frame slot (the engine writes the whole store: a bigger one would run into the next
   slot, or past the pool), as ve_mb_ok() checks it for MPEG-2 */
static int sps_ok(const struct sps *s)
{
	unsigned int rows = s->mbh * (s->frame_mbs_only ? 1 : 2);

	return s->mbw && rows && s->mbw <= AVC_MAX_MBW && rows <= AVC_MAX_MBH &&
	       store_bytes(s->mbw, rows) <= AVC_FRAME_SLOT;
}

static const uint8_t def4_intra[16] = { 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42 };
static const uint8_t def4_inter[16] = { 10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34 };
static const uint8_t def8_intra[64] = {
	6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
	23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
	27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
	31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42 };
static const uint8_t def8_inter[64] = {
	9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
	21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
	24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
	27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35 };

static void default_list(unsigned int i, uint8_t *dst)
{
	if (i < 6)
		memcpy(dst, i < 3 ? def4_intra : def4_inter, 16);
	else
		memcpy(dst, i == 6 ? def8_intra : def8_inter, 64);
}

/* scaling_list() (7.3.2.1.1.1); returns 1 when useDefaultScalingMatrixFlag */
static int read_list(struct bitrd *b, uint8_t *dst, unsigned int size)
{
	int last = 8, next = 8, use_default = 0;

	for (unsigned int j = 0; j < size; j++) {
		if (next) {
			next = (int)(((unsigned int)last + (unsigned int)se(b) + 256u) % 256u);	/* (mod 2^32 first: no overflow) */
			use_default = j == 0 && next == 0;
		}
		dst[j] = (uint8_t)(next ? next : last);
		last = dst[j];
	}
	return use_default;
}

/* The scaling matrix of an SPS (n = 8) or PPS (n = 6 + 2 * transform_8x8_mode): the lists it carries go to out[],
 * returned as a mask (bit i: list i present); fill_matrix() completes the others */
static unsigned int parse_matrix(struct bitrd *b, unsigned int n, int chroma444, uint8_t out[8][64])
{
	unsigned int present = 0;

	for (unsigned int i = 0; i < 8 && i < n; i++)
		if (u(b, 1)) {
			if (read_list(b, out[i], i < 6 ? 16 : 64))
				default_list(i, out[i]);
			present |= 1u << i;
		}
	if (chroma444)			/* 4:4:4 lists 8..11 are not supported: read and drop them */
		for (unsigned int i = 8; i < n && i < 12; i++)
			if (u(b, 1)) {
				uint8_t dummy[64];

				read_list(b, dummy, 64);
			}
	return present;
}

/* the lists not present follow the fall-back rules (7.4.2.1.1 Table 7-2): lists 0/3/6/7 take 'fb' (rule B: the SPS
 * lists) or the default lists (rule A), the others the list before them. Lists past n (the 8x8 lists without
 * transform_8x8_mode) follow the same rule. */
static void fill_matrix(uint8_t out[8][64], unsigned int present, const uint8_t (*fb)[64])
{
	for (unsigned int i = 0; i < 8; i++) {
		unsigned int size = i < 6 ? 16 : 64;

		if (present & 1u << i)
			continue;
		if (i == 0 || i == 3 || i == 6 || i == 7) {
			if (fb)
				memcpy(out[i], fb[i], size);
			else
				default_list(i, out[i]);
		} else {
			memcpy(out[i], out[i - 1], size);
		}
	}
}

/* hrd_parameters (E.1.2): the largest bit_rate of its schedules in kbit/s into *kbps; -1 broken */
static int parse_hrd(struct bitrd *b, uint32_t *kbps, unsigned int *cpb_len, unsigned int *dpb_len)
{
	unsigned int n = ue(b);		/* cpb_cnt_minus1: 0..31 */
	unsigned int scale;
	uint64_t max = 0;

	if (n > 31)
		return -1;
	scale = u(b, 4);		/* bit_rate_scale */
	u(b, 4);			/* cpb_size_scale */
	for (unsigned int i = 0; i <= n; i++) {
		/* BitRate = (bit_rate_value_minus1 + 1) * 2^(6 + bit_rate_scale) bit/s */
		uint64_t bps = ((uint64_t)ue(b) + 1) << (6 + scale);

		if (bps > max)
			max = bps;
		ue(b); u(b, 1);		/* cpb_size_value_minus1, cbr_flag */
	}
	u(b, 5);			/* initial_cpb_removal_delay_length_minus1 */
	*cpb_len = u(b, 5) + 1;		/* cpb_removal_delay_length_minus1: the pic_timing SEI's field sizes */
	*dpb_len = u(b, 5) + 1;		/* dpb_output_delay_length_minus1 */
	u(b, 5);			/* time_offset_length */
	max /= 1000;
	*kbps = max > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)max;
	return 0;
}

/* VUI up to bitstream_restriction: max_dec_frame_buffering for the DPB size; the aspect ratio, the colour description,
   the timing and the HRD bit rate only for avc_info; -1 broken */
static int parse_vui(struct bitrd *b, struct sps *s)
{
	int hrd = 0;
	uint32_t kbps;

	if (u(b, 1)) {				/* aspect_ratio_info_present */
		s->vi.aspect_idc = u(b, 8);
		if (s->vi.aspect_idc == 255) {	/* extended sar */
			s->vi.sar_w = u(b, 16);
			s->vi.sar_h = u(b, 16);
		}
	}
	if (u(b, 1))
		u(b, 1);			/* overscan */
	if (u(b, 1)) {				/* video_signal_type */
		u(b, 3);			/* video_format */
		s->vi.range = (int)u(b, 1);	/* video_full_range_flag */
		if (u(b, 1)) {			/* colour_description_present */
			s->vi.cp = (int)u(b, 8);
			s->vi.tc = (int)u(b, 8);
			s->vi.mc = (int)u(b, 8);
		}
	}
	if (u(b, 1)) {				/* chroma_loc_info */
		ue(b); ue(b);
	}
	if (u(b, 1)) {				/* timing_info */
		s->vi.nuit = u(b, 32);
		s->vi.time_scale = u(b, 32);
		u(b, 1);			/* fixed_frame_rate_flag */
	}
	if (u(b, 1)) {				/* nal_hrd: the rate of the whole stream, taken first */
		if (parse_hrd(b, &kbps, &s->vi.cpb_len, &s->vi.dpb_len))
			return -1;
		s->vi.kbps = kbps;
		hrd = 1;
	}
	if (u(b, 1)) {				/* vcl_hrd (same lengths as nal_hrd when both are there) */
		if (parse_hrd(b, &kbps, &s->vi.cpb_len, &s->vi.dpb_len))
			return -1;
		if (!s->vi.kbps)
			s->vi.kbps = kbps;
		hrd = 1;
	}
	if (hrd)
		u(b, 1);			/* low_delay_hrd_flag */
	s->vi.hrd = (unsigned int)hrd;
	s->vi.pic_struct_present = u(b, 1);	/* pic_struct_present_flag */
	if (u(b, 1)) {				/* bitstream_restriction_flag */
		u(b, 1); ue(b); ue(b); ue(b); ue(b);
		ue(b);				/* max_num_reorder_frames */
		s->d.max_dec_frame_buffering = ue(b);
		if (s->d.max_dec_frame_buffering > 16)
			return -1;
	}
	return 0;
}

/* every SPS starts from zero (the caller's struct); -1: broken, or not what this decoder and the kernel's frame
   stores take (sps_ok) */
static int parse_sps(struct bitrd *b, struct sps *s)
{
	unsigned int profile = u(b, 8);

	memset(s, 0, sizeof(*s));		/* mbaff, has_matrix, sl: nothing from the SPS before */
	s->vi.profile = profile;
	s->vi.range = 0;			/* E.2.1: video_full_range_flag is 0 when not present */
	s->vi.cp = s->vi.tc = s->vi.mc = -1;
	u(b, 8);			/* constraint flags + reserved */
	s->level = u(b, 8);
	ue(b);				/* seq_parameter_set_id */
	if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
	    profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
	    profile == 128 || profile == 138 || profile == 139 || profile == 134) {
		s->chroma = ue(b);
		if (s->chroma > 1)
			return -1;	/* 4:2:2 / 4:4:4: the engine and the frame stores are 4:2:0 */
		if (ue(b) || ue(b))	/* bit_depth_luma_minus8, bit_depth_chroma_minus8: 8 bit only */
			return -1;
		u(b, 1);		/* qpprime_y_zero_transform_bypass_flag */
		if (u(b, 1)) {			/* seq_scaling_matrix_present_flag */
			s->has_matrix = 1;
			fill_matrix(s->sl, parse_matrix(b, s->chroma != 3 ? 8 : 12, s->chroma == 3, s->sl), NULL);
		}
	} else
		s->chroma = 1;
	s->log2_frame = ue(b);			/* log2_max_frame_num_minus4: 0..12 */
	if (s->log2_frame > 12)
		return -1;
	s->log2_frame += 4;
	s->poc_type = ue(b);
	if (s->poc_type > 2)
		return -1;
	s->d.log2_max_frame_num = s->log2_frame;
	s->d.poc_type = s->poc_type;
	if (s->poc_type == 0) {
		s->log2_poc = ue(b);		/* log2_max_pic_order_cnt_lsb_minus4: 0..12 */
		if (s->log2_poc > 12)
			return -1;
		s->log2_poc += 4;
		s->d.log2_max_poc_lsb = s->log2_poc;
	} else if (s->poc_type == 1) {
		s->d.delta_pic_order_always_zero = (int)u(b, 1);
		s->d.offset_for_non_ref_pic = se(b);
		s->d.offset_for_top_to_bottom_field = se(b);
		s->d.num_ref_frames_in_poc_cycle = ue(b);
		if (s->d.num_ref_frames_in_poc_cycle > 255)
			return -1;
		for (unsigned int i = 0; i < s->d.num_ref_frames_in_poc_cycle; i++)
			s->d.offset_for_ref_frame[i] = se(b);
	}
	s->d.max_num_ref_frames = ue(b);
	if (s->d.max_num_ref_frames > 16)
		return -1;
	s->d.gaps_in_frame_num_allowed = (int)u(b, 1);
	s->mbw = ue(b);
	s->mbh = ue(b);
	if (s->mbw >= AVC_MAX_MBW || s->mbh >= AVC_MAX_MBH)	/* (the minus1 values; the frame is checked below) */
		return -1;
	s->mbw++;
	s->mbh++;
	s->frame_mbs_only = u(b, 1);
	if (!s->frame_mbs_only)
		s->mbaff = u(b, 1);
	s->direct8x8 = u(b, 1);
	if (u(b, 1)) {			/* frame_cropping_flag (offsets only reported: avc_info) */
		s->vi.crop_l = ue(b);
		s->vi.crop_r = ue(b);
		s->vi.crop_t = ue(b);
		s->vi.crop_b = ue(b);
	}
	s->d.frame_mbs_only = s->frame_mbs_only;
	s->d.mb_adaptive_frame_field = s->mbaff;
	s->d.pic_width_mbs = s->mbw;
	s->d.pic_height_map_units = s->mbh;
	s->d.level_idc = s->level;
	s->d.max_dec_frame_buffering = 0;
	if (u(b, 1) && parse_vui(b, s))	/* vui_parameters_present_flag */
		return -1;
	s->w = s->mbw * 16;
	s->h = s->mbh * 16 * (s->frame_mbs_only ? 1 : 2);
	return sps_ok(s) ? 0 : -1;
}

static const uint8_t sar_tab[17][2] = {	/* Table E-1, aspect_ratio_idc 1..16 */
{ 0, 0 }, { 1, 1 }, { 12, 11 }, { 10, 11 }, { 16, 11 }, { 40, 33 }, { 24, 11 }, { 20, 11 }, { 32, 11 },
{ 80, 33 }, { 18, 11 }, { 15, 11 }, { 64, 33 }, { 160, 99 }, { 4, 3 }, { 3, 2 }, { 2, 1 },
};

/* the sample aspect ratio the SPS gives (0:0 = none) */
static void sps_sar(const struct sps *s, unsigned int *w, unsigned int *h)
{
	*w = *h = 0;
	if (s->vi.aspect_idc >= 1 && s->vi.aspect_idc <= 16) {
		*w = sar_tab[s->vi.aspect_idc][0];
		*h = sar_tab[s->vi.aspect_idc][1];
	} else if (s->vi.aspect_idc == 255) {
		*w = s->vi.sar_w;
		*h = s->vi.sar_h;
	}
}

/* the coded picture and the part of it to be shown.  7.4.2.1.1: the cropping counts in chroma samples, and in field
   pairs of rows when the frame has fields */
static void sps_crop(const struct sps *s, unsigned int *w, unsigned int *h, struct disp_crop *c)
{
	unsigned int cx = s->chroma ? 2 : 1, cy = (s->chroma ? 2 : 1) * (2 - s->frame_mbs_only);
	uint64_t cw = (uint64_t)cx * ((uint64_t)s->vi.crop_l + s->vi.crop_r);
	uint64_t ch = (uint64_t)cy * ((uint64_t)s->vi.crop_t + s->vi.crop_b);

	*w = s->mbw * 16;
	*h = s->mbh * 16 * (s->frame_mbs_only ? 1 : 2);
	*c = (struct disp_crop){ 0, 0, (uint16_t)*w, (uint16_t)*h };
	if (cw < *w) {			/* (a crop of all of it: not taken) */
		c->x = (uint16_t)(cx * s->vi.crop_l);
		c->w = (uint16_t)(*w - cw);
	}
	if (ch < *h) {
		c->y = (uint16_t)(cy * s->vi.crop_t);
		c->h = (uint16_t)(*h - ch);
	}
}

/* what a taken SPS says about the picture, for the daemon's "event info video" (core/info.h) */
static void avc_info(const struct sps *s)
{
	struct info_video v = { .codec = "h264", .cp = s->vi.cp, .tc = s->vi.tc, .mc = s->vi.mc, .range = s->vi.range,
				.kbps_max = s->vi.kbps, .fps_src = "none" };
	struct disp_crop c;
	char level[12], profile[12];

	sps_crop(s, &v.coded_w, &v.coded_h, &c);
	v.w = c.w;
	v.h = c.h;
	if (s->vi.aspect_idc >= 1 && s->vi.aspect_idc <= 16) {
		v.sar_w = sar_tab[s->vi.aspect_idc][0];
		v.sar_h = sar_tab[s->vi.aspect_idc][1];
	} else if (s->vi.aspect_idc == 255 && s->vi.sar_w && s->vi.sar_h) {
		v.sar_w = s->vi.sar_w;
		v.sar_h = s->vi.sar_h;
	}
	if (s->vi.nuit && s->vi.time_scale) {
		/* E.2.1: a frame lasts 2 ticks (DeltaTfiDivisor of a frame) */
		v.fps_num = s->vi.time_scale;
		v.fps_den = s->vi.nuit;
		if (v.fps_den <= 0x7FFFFFFFu)
			v.fps_den *= 2;
		else
			v.fps_num /= 2;
		v.fps_src = "vui";
	}
	v.scan = s->frame_mbs_only ? "progressive" : s->mbaff ? "mbaff" : "interlaced";
	v.profile = s->vi.profile == 66 ? "baseline" : s->vi.profile == 77 ? "main" : s->vi.profile == 88 ? "extended" :
		    s->vi.profile == 100 ? "high" : s->vi.profile == 110 ? "high10" : NULL;
	if (!v.profile) {
		snprintf(profile, sizeof(profile), "%u", s->vi.profile);	/* profile_idc as it is */
		v.profile = profile;
	}
	if (s->level == 9)
		snprintf(level, sizeof(level), "1b");
	else
		snprintf(level, sizeof(level), "%u.%u", s->level / 10, s->level % 10);
	v.level = level;
	if (v.fps_num && v.fps_den) {	/* known before the first picture: the television may change over now */
		FILE *o = fopen("/tmp/video.fps", "w");

		if (o) {
			fprintf(o, "%u\n", (unsigned)((uint64_t)v.fps_num * 100 / v.fps_den));
			fclose(o);
		}
	}
	info_video(&v);
}

static int parse_pps(struct bitrd *b, struct pps *p, const struct sps *s)
{
	unsigned int id = ue(b);	/* pic_parameter_set_id */

	if (id > 255)
		return -1;
	p->sps = ue(b);
	p->entropy = u(b, 1);
	p->bottom_poc = u(b, 1);
	if (ue(b) > 0)			/* num_slice_groups_minus1 */
		return -1;
	p->l0 = ue(b);
	p->l1 = ue(b);
	if (p->l0 > 31 || p->l1 > 31)	/* num_ref_idx_default_active_minus1 */
		return -1;
	p->wp = u(b, 1);
	p->bipred = u(b, 2);
	{
		int qp = se(b);		/* pic_init_qp_minus26: -26..25 */

		if (qp < -26 || qp > 25)
			return -1;
		p->qp = (unsigned int)(26 + qp);
	}
	se(b);				/* pic_init_qs_minus26 */
	p->chroma_off = (unsigned int)se(b);
	p->deblock = u(b, 1);
	p->constrained = u(b, 1);
	p->redundant = u(b, 1);
	p->t8x8 = 0;
	p->chroma_off2 = p->chroma_off;
	p->pic_matrix = 0;
	p->present = 0;
	if (more_rbsp_data(b)) {
		p->t8x8 = u(b, 1);		/* transform_8x8_mode_flag */
		if (u(b, 1)) {			/* pic_scaling_matrix_present_flag */
			/* (how many lists the PPS carries depends on chroma_format_idc: the SPS known now decides it) */
			p->pic_matrix = 1;
			p->present = parse_matrix(b, 6 + (s->chroma != 3 ? 2u : 6u) * p->t8x8, s->chroma == 3, p->sl);
		}
		p->chroma_off2 = (unsigned int)se(b);
	}
	return (int)id;
}

static int parse_slice(struct bitrd *b, const struct sps *s, struct pps *const *ppss,
		       unsigned int nal_type, unsigned int nal_ref, struct slice *sl)
{
	unsigned int idr = nal_type == 5;
	struct avc_dpb_slice *d = &sl->d;
	const struct pps *p;

	memset(sl, 0, sizeof(*sl));
	sl->first_mb = ue(b);
	sl->type = ue(b) % 5;
	sl->pps_id = ue(b);			/* pic_parameter_set_id: broadcasts use several (e.g. per slice type) */
	if (sl->pps_id > 255 || !(p = ppss[sl->pps_id]))
		return -1;
	sl->frame_num = u(b, (int)s->log2_frame);
	if (!s->frame_mbs_only) {
		sl->field_pic = u(b, 1);	/* field_pic_flag */
		if (sl->field_pic)
			sl->bottom = u(b, 1);	/* bottom_field_flag */
	}
	{
		/* first_mb_in_slice: inside the picture (a field, or MBAFF pairs: half the frame's MBs) */
		unsigned int mbs = s->mbw * s->mbh * (s->frame_mbs_only ? 1 : 2);

		if (sl->field_pic || s->mbaff)
			mbs /= 2;
		if (sl->first_mb >= mbs)
			return -1;
	}
	if (idr)
		d->idr_pic_id = ue(b);
	if (s->poc_type == 0) {
		d->poc_lsb = u(b, (int)s->log2_poc);
		if (p->bottom_poc && !sl->field_pic)
			d->delta_poc_bottom = se(b);
	} else if (s->poc_type == 1 && !s->d.delta_pic_order_always_zero) {
		d->delta_poc[0] = se(b);
		if (p->bottom_poc && !sl->field_pic)
			d->delta_poc[1] = se(b);
	}
	if (p->redundant)
		sl->redundant = ue(b);		/* redundant_pic_cnt */
	if (sl->type == 1)			/* B */
		sl->direct_spatial = u(b, 1);	/* direct_spatial_mv_pred_flag */
	d->num_ref_idx_active[0] = p->l0 + 1;
	d->num_ref_idx_active[1] = sl->type == 1 ? p->l1 + 1 : 0;
	if (sl->type == 0 || sl->type == 1 || sl->type == 3) {	/* P / B / SP */
		sl->ovr = u(b, 1);		/* num_ref_idx_active_override_flag */
		if (sl->ovr) {
			/* num_ref_idx_lX_active_minus1: 0..15 for a frame, 0..31 for a field (checked before the + 1,
			   which would wrap a broken 0xFFFFFFFF to 0) */
			unsigned int max = sl->field_pic ? 31 : 15;

			sl->ovr_l0 = ue(b);
			if (sl->ovr_l0 > max)
				return -1;
			d->num_ref_idx_active[0] = sl->ovr_l0 + 1;
			if (sl->type == 1) {
				sl->ovr_l1 = ue(b);
				if (sl->ovr_l1 > max)
					return -1;
				d->num_ref_idx_active[1] = sl->ovr_l1 + 1;
			}
		}
	}
	if (d->num_ref_idx_active[0] > 32 || d->num_ref_idx_active[1] > 32)
		return -1;
	if (sl->type != 2 && sl->type != 4) {	/* ref_pic_list_modification */
		for (unsigned int l = 0; l < (sl->type == 1 ? 2u : 1u); l++) {
			if (!u(b, 1))
				continue;
			for (unsigned int guard = 0; guard < 66; guard++) {
				unsigned int idc = ue(b);

				if (idc >= 3)
					break;
				if (d->nmod[l] < AVC_DPB_MAX_MODS) {
					d->mod[l][d->nmod[l]].idc = idc;
					d->mod[l][d->nmod[l]].val = ue(b);
					d->nmod[l]++;
				} else
					ue(b);
			}
		}
	}
	if ((p->wp && (sl->type == 0 || sl->type == 3)) || (p->bipred == 1 && sl->type == 1)) {	/* pred_weight_table */
		sl->weighted = 1;
		sl->wt.ldenom = ue(b);		/* luma_log2_weight_denom */
		if (s->chroma)
			sl->wt.cdenom = ue(b);	/* chroma_log2_weight_denom */
		if (sl->wt.ldenom > 7 || sl->wt.cdenom > 7)
			return -1;
		for (unsigned int l = 0; l < (sl->type == 1 ? 2u : 1u); l++)
			for (unsigned int i = 0; i < d->num_ref_idx_active[l]; i++) {
				__typeof__(sl->wt.e[0][0]) *e = &sl->wt.e[l][i];

				e->lw = 1 << sl->wt.ldenom;
				e->cw[0] = e->cw[1] = 1 << sl->wt.cdenom;
				if ((e->lf = (int)u(b, 1))) {
					e->lw = se(b);
					e->lo = se(b);
				}
				if (s->chroma && (e->cf = (int)u(b, 1)))
					for (int c = 0; c < 2; c++) {
						e->cw[c] = se(b);
						e->co[c] = se(b);
					}
			}
	}
	if (nal_ref && idr) {
		d->no_output_of_prior_pics = (int)u(b, 1);
		d->long_term_reference_flag = (int)u(b, 1);
	} else if (nal_ref && u(b, 1)) {	/* adaptive_ref_pic_marking_mode_flag: MMCO list */
		unsigned int op;

		d->adaptive_marking = 1;
		while ((op = ue(b)) != 0 && op < 7) {
			struct avc_dpb_mmco m = { .op = op };

			if (op == 1 || op == 3)
				m.diff_minus1 = ue(b);		/* difference_of_pic_nums_minus1 */
			if (op == 2)
				m.long_term_pic_num = ue(b);
			if (op == 3 || op == 6)
				m.long_term_frame_idx = ue(b);
			if (op == 4)
				m.max_long_term_idx_plus1 = ue(b);
			if (d->nmmco < AVC_DPB_MAX_MMCO)
				d->mmco[d->nmmco++] = m;
		}
	}
	if (p->entropy && sl->type != 2 && sl->type != 4)
		ue(b);				/* cabac_init_idc */
	{
		int dq = se(b);			/* slice_qp_delta: the QP stays in 0..51 */

		if (dq < -51 || dq > 51 || (int)p->qp + dq < 0 || (int)p->qp + dq > 51)
			return -1;
		sl->qp = (int)p->qp + dq;	/* 26 + pic_init_qp_minus26 + slice_qp_delta */
	}
	if (p->deblock) {
		sl->deblock = ue(b);		/* disable_deblocking_filter_idc */
		if (sl->deblock != 1) {
			sl->alpha = se(b);	/* slice_alpha_c0_offset_div2 */
			sl->beta = se(b);
		}
	}
	if (p->entropy)				/* cabac_alignment_one_bit */
		b->bit = (b->bit + 7) & ~7u;
	if (b->bit >= b->len * 8)
		return -1;			/* the header ran past the bytes there are (a cut slice): no data to decode */
	sl->data_bit = (unsigned int)b->bit;
	d->first_mb = sl->first_mb;
	d->slice_type = sl->type;
	d->frame_num = sl->frame_num;
	d->field_pic = (int)sl->field_pic;
	d->bottom_field = (int)sl->bottom;
	d->idr = (int)idr;
	d->nal_ref_idc = nal_ref;
	d->direct_spatial = (int)sl->direct_spatial;
	return 0;
}

static void add(struct ali_ve_avc_write *w, unsigned int *n, unsigned int off, unsigned int val)
{
	if (*n >= MAX_W)
		return;
	w[*n].offset = off;
	w[*n].value = val;
	(*n)++;
}

struct srec {			/* one slice of the picture being collected */
	struct slice sl;
	unsigned int nal_ref;
	const struct pps *pps;	/* the slice's own PPS (7.4.3: the same in all slices of a picture, new_picture()) */
	size_t off;		/* start code offset from the picture start */
	unsigned int first_bit;	/* data start, bits from the picture start (escaped bytes) */
	unsigned int give;	/* NAL bytes the engine may read (with the next start code) */
	unsigned int nrec;	/* reference list records (+0x40) of this slice */
	uint32_t rec[32];
};

/* buffer table items 0..2 of the frame stores: POC top / bottom, structure and marking */
struct tabent { unsigned int slot, i0, i1, i2; };
struct pictab { unsigned int n; struct tabent e[AVC_DPB_MAX_SLOTS]; };

static unsigned int g_stride;		/* bytes between frame stores (vmem_frames) */
static int g_new_stores;		/* the engine does not have the stores' addresses yet */
static unsigned int g_nslots;
/* one srec is ~4 KiB (struct slice with the mmco/mod/weight tables): 256 of them were a 1 MiB .bss, which the no-MMU exec
 * cannot load as one block. 16 slices per picture cover the 1080i test stream (1 slice per picture). A picture with more
 * slices is not decoded (avc_play): reported, counted. */
#define MAX_SLICES	16

/* registers of one slice, as the firmware writes them (A54 trace: every slice repeats the whole set, ends with waits + clear) */
static void build_slice(struct ali_ve_avc_write *w, unsigned int *nw, const struct sps *s,
			const struct srec *r, const struct ali_ve_pool *pool, unsigned int slot,
			const struct pictab *tab, unsigned int pic_end_bits, int full)
{
	const struct slice *sl = &r->sl;
	const struct pps *p = r->pps;
	unsigned int mbx = sl->first_mb % s->mbw, mby = sl->first_mb / s->mbw, nal_ref = r->nal_ref;
	unsigned int rows = s->mbh * (s->frame_mbs_only ? 1 : 2);	/* MB rows of the frame (mbh = map units) */

	if (s->mbaff && !sl->field_pic)
		mby *= 2;		/* MBAFF: first_mb_in_slice counts MB pairs */
	unsigned int fb = 0x80000000U | slot << 8;
	unsigned int yl = (unsigned int)(pool->frames + slot * g_stride);

	if (full) {
		add(w, nw, 0x00, (s->mbh - 1) | ((s->mbw - 1) << 8) |
		    s->direct8x8 << 16 | s->mbaff << 17 | s->frame_mbs_only << 18 |
		    s->chroma << 19 | s->level << 21);
		add(w, nw, 0x04, p->entropy << 15 | p->redundant << 31 | p->constrained << 1 |
		    p->t8x8 | p->bipred << 2 | p->wp << 4 | p->l1 << 5 | p->l0 << 10);
	}
	/* A54 golden trace (h264_a54_golden_trace.md): b2 = direct_spatial_mv_pred of a B slice, b5 = first slice */
	add(w, nw, 0x08, mbx << 24 | mby << 16 | (nal_ref != 0) << 12 | sl->type << 8 |
	    (sl->first_mb == 0) << 5 | sl->field_pic << 4 | sl->bottom << 3 | sl->direct_spatial << 2);
	/* +0C (A54 firmware): b28:24 num_ref_idx_l0_active_minus1, b20:16 l1, b12 = num_ref_idx_active_override_flag
	   (then b28:24/b20:16 come from the slice header instead of the PPS defaults), b9:8 disable_deblocking_filter_idc,
	   b7:4 alpha_c0_offset_div2, b3:0 beta_offset_div2 */
	add(w, nw, 0x0C, ((sl->ovr ? sl->ovr_l0 : p->l0) & 31) << 24 | ((sl->ovr ? sl->ovr_l1 : p->l1) & 31) << 16 | sl->ovr << 12 |
	    (sl->deblock & 3) << 8 | ((unsigned int)sl->alpha & 15) << 4 | ((unsigned int)sl->beta & 15));
	if (full) {
		/* explicit weighted prediction (docs/research/avc_a54_weights.md, from the A54 trace): +0x10 = luma denom << 28 |
		   chroma denom << 24; +0x14 = one word per entry: flag << 31 | idx << 16 | (offset & 0xFF) << 8 | (weight & 0xFF),
		   luma entries idx 0..n-1 first, then chroma Cb idx 0x20+2i and Cr 0x21+2i; an entry without flag holds weight
		   1 << denom and offset 0. Only list 0 is written (B slices with explicit weights are not verified). */
		if (sl->weighted) {
			/* B slices (weighted_bipred_idc 1): list 1 has its own index ranges in the same tables, measured on the
			   board (no firmware trace has explicit B weights): luma L0 0x00.., chroma L0 0x20.., luma L1 0x60.., chroma
			   L1 0x80.. (Cb, Cr interleaved) */
			const unsigned int nl = sl->type == 1 ? 2 : 1, l1base = 0x60, l1cb = 0x80;

			add(w, nw, 0x10, sl->wt.ldenom << 28 | sl->wt.cdenom << 24);
			for (unsigned int l = 0; l < nl; l++)
				for (unsigned int i = 0; i < sl->d.num_ref_idx_active[l] && i < 32u; i++) {
					const int lf = sl->wt.e[l][i].lf;

					add(w, nw, 0x14, (unsigned int)lf << 31 | (l ? l1base + i : i) << 16 |
					    ((unsigned int)sl->wt.e[l][i].lo & 0xFF) << 8 | ((unsigned int)sl->wt.e[l][i].lw & 0xFF));
				}
			for (unsigned int l = 0; l < nl; l++)
				for (unsigned int i = 0; i < sl->d.num_ref_idx_active[l] && i < 32u; i++)
					for (unsigned int c = 0; c < 2; c++)
						add(w, nw, 0x14, (unsigned int)sl->wt.e[l][i].cf << 31 |
						    (l ? l1cb + 2 * i + c : 0x20 + 2 * i + c) << 16 |
						    ((unsigned int)sl->wt.e[l][i].co[c] & 0xFF) << 8 | ((unsigned int)sl->wt.e[l][i].cw[c] & 0xFF));
		} else {
			add(w, nw, 0x10, 0);
			add(w, nw, 0x14, 0);
		}
		if (p->pic_matrix || s->has_matrix) {
			/* docs/research/avc_a54_scaling.md: the 8 effective lists (4x4 x6, 8x8 x2), 8 / 32 words each, two raster-order
			   weights per word: list << 16 | (first word of a list: 0x100000) | w[2k] | w[2k+1] << 8.  The lists the
			   PPS leaves out come from the active SPS (fall-back rule B) or the defaults (rule A). */
			uint8_t eff[8][64];
			const uint8_t (*lists)[64] = s->sl;
			static const uint8_t zz4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
			static const uint8_t zz8[64] = {
				0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
				12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
				35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
				58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

			if (p->pic_matrix) {
				memcpy(eff, p->sl, sizeof(eff));
				fill_matrix(eff, p->present, s->has_matrix ? s->sl : NULL);
				lists = eff;
			}
			for (unsigned int l = 0; l < 8; l++) {
				unsigned int cnt = l < 6 ? 16 : 64;
				const uint8_t *zz = l < 6 ? zz4 : zz8;
				uint8_t r[64];

				for (unsigned int k = 0; k < cnt; k++)
					r[zz[k]] = lists[l][k];
				for (unsigned int k = 0; k < cnt / 2; k++)
					add(w, nw, 0x18, l << 16 | (k == 0 ? 0x100000U : 0) | r[2 * k] | (unsigned int)r[2 * k + 1] << 8);
			}
		} else
			add(w, nw, 0x18, 0x00800000);	/* flat scaling matrices */
	}
	add(w, nw, 0x1C, ((unsigned int)sl->qp & 63) | (p->chroma_off & 63) << 8 | (p->chroma_off2 & 63) << 16);
	if (full) {
		add(w, nw, 0xE8, 20);
		/* b10: motion data for the deinterlacer (page 0x4300, set up by the kernel); the firmware also sets b8: DView
		   output, not wanted */
		add(w, nw, 0x80, 0x00006000U | (s->mbw << 16) | (g_maf ? 1U << 10 : 0));
	}
	if (sl->first_mb == 0)
		add(w, nw, 0x8C, 0);
	if (full) {
		add(w, nw, 0x50, (unsigned int)pool->mbcol);	/* physical addresses, as the firmware */
		add(w, nw, 0x54, (unsigned int)pool->neigh);
		/* reference list records (A54 trace: after +0x54, one per list index, none for I slices) */
		for (unsigned int i = 0; i < r->nrec; i++)
			add(w, nw, 0x40, r->rec[i]);
		/* the frame buffer being decoded: luma, chroma, then items 0..2 (POCs, structure/marking) of the stores in use */
		add(w, nw, 0x44, fb | 3); add(w, nw, 0x48, yl);
		add(w, nw, 0x44, fb | 4); add(w, nw, 0x48, yl + s->mbw * ((rows + 1) / 2) * 512);
		for (unsigned int i = 0; i < tab->n; i++) {
			unsigned int tb = 0x80000000U | tab->e[i].slot << 8;

			add(w, nw, 0x44, tb | 0); add(w, nw, 0x48, tab->e[i].i0);
			add(w, nw, 0x44, tb | 1); add(w, nw, 0x48, tab->e[i].i1);
			add(w, nw, 0x44, tb | 2); add(w, nw, 0x48, tab->e[i].i2);
		}
		add(w, nw, 0x4C, slot);	/* slots are numbered from 0, as in the firmware */
	}
	/* the stream base (+0x30) is 256-byte aligned: a picture elsewhere in the ring starts that many bits in */
	add(w, nw, 0x34, r->first_bit + (g_pic_off & 0xFF) * 8);
	add(w, nw, 0x38, (unsigned int)((r->off + r->give) * 8) - r->first_bit);	/* bits, same with any base */
	if (full) {
		add(w, nw, 0x3C, ((unsigned int)pool->vbv + g_pic_off + (pic_end_bits >> 3) + 255) & 0x0FFFFF00U);
		add(w, nw, 0x30, (((unsigned int)pool->vbv + (g_pic_off & ~0xFFu)) & 0x0FFFFF00U) | 0x70000000U);
	}
	add(w, nw, 0x84, 0xF);		/* start */
	add(w, nw, 0x88 | ALI_VE_AVC_WAIT, 1);	/* queue record type 4: wait until +0x88 bit 0 reads 1 (finished) */
	add(w, nw, 0x88, 5);		/* then clear the status (A54 H.264 HAL, h264_a54_hal.md) */
}

/* the slice header is parsed from the unescaped bytes: weighted-prediction tables, reordering and MMCO lists are the
   biggest parts of it (a few hundred bytes at most); the rest of a slice is the hardware's */
#define RBSP_MAX 2048

/* the big working buffers of one H.264 source: heap, not bss. avc_open() allocates them (in play_body, for an H.264
   stream), avc_close() frees them and the PPS copies; a new source starts with no PPS known */
struct avc_work {
	struct srec sr[MAX_SLICES];
	struct ali_ve_avc_write w[MAX_W], blk[MAX_W];
	struct pictab tab;
	uint8_t rbsp[RBSP_MAX];
	unsigned int gone[RBSP_MAX];	/* emulation prevention bytes removed before rbsp[i] */
	struct pps *ppss[256];		/* every PPS seen, by id (allocated on demand) */
	struct sps sps_new, sps_last;	/* the SPS being parsed, the last one taken (as parsed) */
};
static struct avc_work *g_wk;
static unsigned int g_split_drops;	/* pictures of more than MAX_SLICES slices, not decoded */
static unsigned int g_oversize_drops;	/* pictures larger than the VBV: their slices past it are not decoded */

void avc_close(void)
{
	if (!g_wk)
		return;
	for (unsigned int i = 0; i < 256; i++)
		free(g_wk->ppss[i]);
	pages_free(g_wk, sizeof(*g_wk));
	g_wk = NULL;
}

/* a new source: the work buffers, and the parser's state as a new process had it */
int avc_open(void)
{
	avc_close();
	g_sei_pic_struct = -1;		/* (a pic_timing SEI left from the previous run is not for this one's first picture) */
	g_wait_idr = 0;
	g_skip_pic = 0;
	g_late_field = -1;
	g_late_skips = 0;
	memset(&g_lean, 0, sizeof(g_lean));
	memset(&g_pipe, 0, sizeof(g_pipe));
	g_pipe.off = !access("/tmp/avc-sync", F_OK);	/* (test) */
	g_split_drops = 0;
	g_oversize_drops = 0;
	memset(&g_prev, 0, sizeof(g_prev));
	g_pes_valid = 0;
	g_pes_frames = 0;
	g_vbv = VBV_MAX;
	memset(&g_app, 0, sizeof(g_app));
	memset(g_hist, 0, sizeof(g_hist));
	memset(g_has_pts, 0, sizeof(g_has_pts));
	g_wk = pages_alloc(sizeof(*g_wk));
	return g_wk ? 0 : -ENOMEM;
}


/* items 0..2 for the stores (the picture being decoded first): see docs/research/avc_a54_interlace.md (2) */
static unsigned int mark_of(const struct avc_dpb_store *st, int f)
{
	if (!st->present[f])
		return 3;			/* not decoded yet */
	return st->ref[f] == 1 ? 0u : st->ref[f] == 2 ? 1u : 2u;	/* short-term, long-term, unused */
}

static void make_tab(struct pictab *t, const struct avc_dpb *d, const struct avc_dpb_pic *pic, int cur_ref)
{
	t->n = 0;
	for (int pass = 0; pass < 2; pass++)
		for (unsigned int i = 0; i < d->nslots; i++) {
			const struct avc_dpb_store *st = &d->st[i];
			unsigned int top, bot, curm = cur_ref ? 0u : 2u;

			if (!st->used || (pass == 0) != ((int)i == pic->slot))
				continue;
			top = mark_of(st, 0);
			bot = mark_of(st, 1);
			if ((int)i == pic->slot) {
				if (pic->structure != AVC_BOTTOM)
					top = curm;
				if (pic->structure != AVC_TOP)
					bot = curm;
			}
			t->e[t->n++] = (struct tabent){ i, (unsigned int)st->poc[0], (unsigned int)st->poc[1],
							(unsigned int)st->coding << 8 | top << 4 | bot };
		}
}

/* SEI (7.3.2.3, D.1): only pic_timing's pic_struct (D.2.3), for the display: whether a frame of an interlaced stream
   holds two fields or one progressive picture (film in 1080i).  Its fields before pic_struct have the sizes from
   the active SPS's HRD; without pic_struct_present_flag there is nothing to read.  -1 when absent. */
static int parse_sei_pic_struct(struct bitrd *b, const struct sps *s)
{
	while (b->bit + 16 <= b->len * 8) {
		unsigned int type = 0, size = 0, c;
		size_t end;

		do {
			c = u(b, 8);
			type += c;
		} while (c == 255 && b->bit + 8 <= b->len * 8);
		do {
			c = u(b, 8);
			size += c;
		} while (c == 255 && b->bit + 8 <= b->len * 8);
		end = b->bit + (size_t)size * 8;
		if (end > b->len * 8)
			return -1;
		if (type == 1) {		/* pic_timing */
			if (!s->vi.pic_struct_present)
				return -1;
			if (s->vi.hrd) {
				u(b, s->vi.cpb_len);	/* cpb_removal_delay */
				u(b, s->vi.dpb_len);	/* dpb_output_delay */
			}
			c = u(b, 4);
			return c <= 8 ? (int)c : -1;
		}
		b->bit = end;
		if (b->bit + 8 <= b->len * 8 && b->p[b->bit / 8] == 0x80)
			break;			/* rbsp_trailing_bits */
	}
	return -1;
}

/* a frame of an interlaced stream: 1 progressive (pic_struct 0 frame, 7/8 frame doubling/tripling), 0 two fields */
static int frame_progressive(int ps)
{
	return ps == 0 || ps == 7 || ps == 8;
}

/* display of decoded pictures (M2V_DISPLAY=1, tsplay): disp.c */
static void vpo_show(const struct avc_dpb_out *o)
{
	unsigned int flags = 0;

	if (!disp_on)
		return;
	if (o->structure == AVC_FRAME) {
		/* a frame of an interlaced stream (MBAFF, a field pair) keeps its fields, unless pic_struct says it is one
		   progressive picture; the field order: pic_struct, else the POCs */
		int ps = g_pic_struct[o->user % 64];

		if (g_dpb.sps.frame_mbs_only || frame_progressive(ps))
			flags = ALI_VPO_PROGRESSIVE;
		else if (ps == 4 || ps == 6 || ps == 2)	/* bottom-top (-bottom); a field pair: its first field bottom */
			flags = ALI_VPO_BFF;
		else if (ps < 0 && o->bff)
			flags = ALI_VPO_BFF;
	} else if (o->structure == AVC_BOTTOM)
		flags = ALI_VPO_BFF;
	disp_show((unsigned int)o->slot, flags, 2, g_has_pts[o->user % 64], g_pts[o->user % 64]);
}

static unsigned int pipe_busy(void)	/* slots the engine still writes */
{
	unsigned int m = 0;

	for (int i = 0; i < g_pipe.n; i++)
		m |= 1u << g_pipe.q[i].slot;
	return m;
}

static unsigned int pipe_held(void)	/* and those decoded or not that wait to be shown */
{
	unsigned int m = pipe_busy();

	for (int i = 0; i < g_pipe.nout; i++)
		m |= 1u << g_pipe.out[i].slot;
	return m;
}

size_t avc_keep(size_t keep)	/* what the ring may give back (m2vplay.c) */
{
	return g_pipe.n && g_pipe.q[0].at < keep ? g_pipe.q[0].at : keep;
}

static void pipe_show(void)
{
	while (g_pipe.nout && !(pipe_busy() & 1u << g_pipe.out[0].slot)) {
		vpo_show(&g_pipe.out[0]);
		memmove(g_pipe.out, g_pipe.out + 1, (unsigned int)--g_pipe.nout * sizeof(g_pipe.out[0]));
	}
}

static void pipe_reap(void)	/* wait for the oldest submitted picture */
{
	struct ali_ve_done d;
	ssize_t r;
	unsigned long us;

	do
		r = read(g_pipe.fd, &d, sizeof(d));
	while (r < 0 && errno == EINTR);
	if (r != (ssize_t)sizeof(d)) {
		perror("avc: read of a decoded picture");
		g_pipe.n = 0;		/* (nothing to wait for any more) */
		g_pipe.err = 1;
	} else {
		us = (unsigned long)(d.decode_ns / 1000);
		g_app.engine_us += us;
		g_app.over += us > 20000;
		hist_add(us);
		if (us > g_app.max_us)
			g_app.max_us = us;
		g_lean.us += us;
		g_lean.decoded++;
		if (d.error) {
			printf("avc: picture: engine error %u (mbs %u)\n", d.error, d.mbs);
			g_pipe.err = 1;
		}
		g_pipe.q[0] = g_pipe.q[1];
		g_pipe.n--;
	}
	pipe_show();
}

static void pipe_drain(void)
{
	while (g_pipe.n)
		pipe_reap();
	pipe_show();
}

static void drain_output(void)
{
	struct avc_dpb_out o;

	while (avc_dpb_output(&g_dpb, &o)) {
		if (!disp_sync)
			printf("avc: output picture %lu slot %d poc %d\n", o.user, o.slot, o.poc);
		if (g_pipe.nout == PIPE_OUT)
			pipe_drain();
		g_pipe.out[g_pipe.nout++] = o;
		pipe_show();
	}
}

/* live input lost pictures: output what the DPB holds, start it over, decode again from the next IDR */
static void avc_dpb_restart(void)
{
	struct avc_dpb_sps sps = g_dpb.sps;	/* avc_dpb_init clears the DPB it is given */

	pipe_drain();
	avc_dpb_flush(&g_dpb);
	drain_output();
	avc_dpb_init(&g_dpb, &sps, g_nslots);
	g_dpb.conceal = es_ring;
	g_wait_idr = 1;
}

/* decode one picture: all its slices go to the engine in as few queue runs as the 496 record limit allows */
static int flush_picture(int fd, const uint8_t *pic, size_t piclen, struct srec *sr, unsigned int ns,
			 const struct sps *s, const struct ali_ve_pool *pool,
			 unsigned int *frames, unsigned int *slot)
{
	struct ali_ve_avc_write *w = g_wk->w, *blk = g_wk->blk;
	struct pictab *tab = &g_wk->tab;
	unsigned int k = 0, passes = 0, nw;
	unsigned long t0, dt, total = 0;

	struct avc_dpb_pic dp;
	int rc;

	if (!ns)
		return 0;
	/* a gap fill (lost pictures, live input) stores several pictures at once: a slot freed for it may wait in the output
	 * queue or on screen.  The fill goes on where it stopped (-ENOSPC): show what is due, wait for slots, go on. */
	for (unsigned int tries = 0;; tries++) {
		/* a slot the display does not hold: the VPO hands them back as pictures leave the screen (this paces decoding) */
		for (unsigned int wt = 0;; wt++) {
			disp_reap(0);
			g_dpb.held = disp_held | pipe_held();
			if (avc_dpb_can_begin(&g_dpb))
				break;
			if (g_pipe.n || g_pipe.nout) {
				pipe_drain();
				continue;
			}
			if (wt == 30) {			/* ~3 s without a frame store: say why */
				printf("avc: picture %u waits for a frame store: held %#x pend %d clock held %d\n", *frames,
				       disp_held, g_dpb.pend, (int)disp_clock_held);
				for (unsigned int i = 0; i < g_dpb.nslots; i++) {
					const struct avc_dpb_store *st = &g_dpb.st[i];

					printf("avc:   slot %u used %d in_dpb %d output %d ref %d/%d frame_num %u nonexist %d\n", i,
					       st->used, st->in_dpb, st->output, st->ref[0], st->ref[1], st->frame_num, st->nonexisting);
				}
				fflush(stdout);
			}
			if (stop_req)			/* a stop or a seek: no wait for a slot that may never come back */
				return 1;
			disp_reap(100);
		}
		rc = avc_dpb_begin(&g_dpb, &sr[0].sl.d, *frames, &dp);
		if (rc != -ENOSPC || !es_ring || tries >= 16 || g_dpb.cur != -1 || (!g_dpb.outq_count && !disp_held))
			break;
		drain_output();
	}
	g_pic_struct[*frames % 64] = (int8_t)g_sei_pic_struct;
	g_sei_pic_struct = -1;
	/* motion data for the deinterlacer: frames of an interlaced SD stream that are not progressive pictures (field
	   pictures, PAFF, are shown as bob for now: their flag map is set to "moving"; HD H.264 is shown as bob, disp.c) */
	g_maf = disp_on && s->w <= 720 && !s->frame_mbs_only && !sr[0].sl.field_pic && !frame_progressive(g_pic_struct[*frames % 64]);
	g_has_pts[*frames % 64] = es_ring && ring_pts_au((size_t)(pic - es), &g_pts[*frames % 64], &g_pes_au[*frames % 64]);
	{
		if (rc) {
			printf("avc: picture %u: DPB begin failed (%d)%s\n", *frames, rc,
			       es_ring ? ": restarting the DPB at the next IDR" : "");
			if (!es_ring)
				return 1;
			/* live input lost pictures (frame_num gap, unpaired field): start over */
			avc_dpb_restart();
			return 0;
		}
		*slot = (unsigned int)dp.slot;
		if (g_has_pts[*frames % 64]) {
			/* one PES = one pts, but a PES can hold several pictures (1-seg: 4-5): only the first one gets it, the
			   others follow at the frame period (disp_show), which the pts steps between the PESs tell */
			if (g_pes_valid && g_pes_au[*frames % 64] == g_pes_id) {
				g_has_pts[*frames % 64] = 0;
			} else {
				if (g_pes_valid && g_pes_frames >= 2) {
					uint64_t d = (g_pts[*frames % 64] - g_pes_pts) & 0x1FFFFFFFFULL;
					uint64_t t = d / g_pes_frames;

					if (t >= 1500 && t <= 9000)
						disp_frame_ticks = (uint32_t)t;
				}
				g_pes_valid = 1;
				g_pes_id = g_pes_au[*frames % 64];
				g_pes_pts = g_pts[*frames % 64];
				g_pes_frames = 0;
			}
		}
		if (!dp.second_field)
			g_pes_frames++;
		make_tab(tab, &g_dpb, &dp, sr[0].nal_ref != 0);
		for (unsigned int k = 0; k < ns; k++) {
			struct avc_dpb_lists l;
			unsigned int n;

			sr[k].nrec = 0;
			if (sr[k].sl.type == 2 || sr[k].sl.type == 4)
				continue;
			rc = avc_dpb_lists(&g_dpb, &sr[k].sl.d, &l);
			if (rc) {
				printf("avc: picture %u slice %u: reference lists failed (%d)%s\n", *frames, k, rc,
				       es_ring ? ": restarting the DPB at the next IDR" : "");
				if (!es_ring)
					return 1;
				avc_dpb_restart();	/* references lost with the dropped pictures */
				return 0;
			}
			n = l.n[0] > l.n[1] ? l.n[0] : l.n[1];
			for (unsigned int i = 0; i < n && i < 32; i++) {
				uint32_t v = avc_dpb_rec40(&l, i);

				sr[k].rec[sr[k].nrec++] = v;
			}
		}
	}
	/* ring: the picture is already in the VBV (SGDMA-written, caches invalidated by the kernel) */
	g_pic_off = (unsigned int)(pic - es);
	t0 = us_now();
	while (k < ns) {
		struct ali_ve_status st;
		int r, first_in_pass = 1;
		unsigned int n0 = k;

		nw = 0;
		if (g_new_stores) {		/* the firmware starts the first picture with luma/chroma of every slot */
			g_new_stores = 0;
			for (unsigned int j = 0; j < g_nslots; j++) {
				unsigned int yk = (unsigned int)(pool->frames + j * g_stride);

				add(w, &nw, 0x44, 0x80000000U | j << 8 | 3); add(w, &nw, 0x48, yk);
				add(w, &nw, 0x44, 0x80000000U | j << 8 | 4);
				add(w, &nw, 0x48, yk + s->mbw * ((s->mbh * (s->frame_mbs_only ? 1 : 2) + 1) / 2) * 512);
			}
		}
		while (k < ns) {
			unsigned int nb = 0;

			build_slice(blk, &nb, s, &sr[k], pool, *slot, tab, (unsigned int)(piclen * 8), 1);
			if (nw + nb > 496) {
				if (first_in_pass) {
					printf("avc: one slice needs %u records\n", nb);
					return 1;
				}
				break;
			}
			memcpy(w + nw, blk, nb * sizeof(w[0]));
			nw += nb;
			first_in_pass = 0;
			k++;
		}
		{
			unsigned long t1 = us_now();

			/* every pass: the kernel sets the deinterlacer's page after its engine reset (the indices move on per
			   picture) */
			uint32_t fl = ALI_VE_AVC_SLOT | *slot << ALI_VE_AVC_SLOT_SHIFT | (g_maf ? ALI_VE_AVC_MAF : 0);

			/* a whole picture of one run, from the ring, without motion data: submitted and not waited for */
			if (es_ring && disp_on && disp_sync && !g_maf && !g_pipe.off && !n0 && k == ns) {
				struct ali_ve_submit sub = { .seq = g_pipe.seq++, .codec = ALI_VE_CODEC_H264,
							     .recon = (uint8_t)*slot, .fwd = ALI_VE_SLOT_NONE,
							     .bwd = ALI_VE_SLOT_NONE, .count = nw,
							     .writes = (uint64_t)(uintptr_t)w };

				if (!ioctl(fd, ALI_VE_IOCSUBMIT, &sub)) {
					g_pipe.q[g_pipe.n].slot = (int)*slot;
					g_pipe.q[g_pipe.n++].at = (size_t)(pic - es);
					if (g_pipe.n == 2)
						pipe_reap();
					passes++;
					g_app.runs++;
					g_app.records += nw;
					break;
				}
				perror("avc: ALI_VE_IOCSUBMIT");
				g_pipe.off = 1;
			}
			pipe_drain();	/* (IOCAVC is refused while pictures are queued) */
			r = ioctl(fd, ALI_VE_IOCAVC, &(struct ali_ve_avc){ .count = nw, .flags = fl,
									    .writes = (uint64_t)(uintptr_t)w });
			dt = us_now() - t1;
			g_lean.us += dt;
		}
		if (!passes++)
			g_lean.decoded++;
		if (r < 0 && es_ring) {
			/* live input: a damaged picture (lost packets); the engine resets itself, the stream goes on */
			printf("avc: picture %u: engine error (%s): restarting the DPB at the next IDR\n", *frames,
			       strerror(errno));
			avc_dpb_restart();
			return 0;
		}
		if (r < 0) {
			perror("ALI_VE_IOCAVC");
			printf("avc: picture %u: slices %u..%u, %u records: failed\n", *frames, n0, k - 1, nw);
			/* diagnosis: the DPB as the engine was asked to use it */
			printf("avc: failed picture: slot %u structure %d second %d idr %d nal_ref %u frame_num %u\n",
			       *slot, (int)g_dpb.cur_structure, (int)g_dpb.cur_second, (int)g_dpb.cur_idr,
			       (unsigned int)sr[0].nal_ref, (unsigned int)sr[0].sl.d.frame_num);
			for (unsigned int i = 0; i < g_dpb.nslots; i++) {
				const struct avc_dpb_store *st = &g_dpb.st[i];

				printf("avc:   slot %u used %d in_dpb %d output %d ref %d/%d poc %d/%d frame_num %u nonexist %d\n",
				       i, st->used, st->in_dpb, st->output, st->ref[0], st->ref[1], st->poc[0], st->poc[1],
				       st->frame_num, st->nonexisting);
			}
			printf("avc:   slice 0 lists: nrec %u first recs", sr[0].nrec);
			for (unsigned int i = 0; i < sr[0].nrec && i < 8; i++)
				printf(" %08x", sr[0].rec[i]);
			printf("\n");
			dump_app_stats();
			hw_regs_dump("AVC IOCAVC failure");
			return 1;
		} else if (ioctl(fd, ALI_VE_IOCSTATUS, &st) == 0 && st.error) {
			printf("avc: picture %u: pass %u: mbs=%u error=%u status=%08x\n", *frames, passes, st.mbs, st.error, st.status);
		}
		total += dt;
		g_app.runs++;
		g_app.records += nw;
		g_app.engine_us += dt;
	}
	t0 = us_now() - t0;
	g_app.wall_us += t0;
	g_app.over += total > 20000;
	if (total)
		hist_add(total);	/* (a submitted picture: counted when reaped) */
	if (total > g_app.max_us)
		g_app.max_us = total;
	if (!disp_sync)
		printf("avc: picture %u: %u slices, %u run(s), engine run %lu us (total %lu us), slot %u\n", *frames, ns, passes, total, t0, *slot);
	{
		int rc = avc_dpb_end(&g_dpb, &sr[0].sl.d);

		if (g_pipe.err) {
			printf("avc: picture %u: restarting the DPB at the next IDR\n", *frames);
			avc_dpb_restart();
			g_pipe.err = 0;
			(*frames)++;
			return 0;
		}
		if (rc && es_ring) {
			printf("avc: picture %u: DPB end failed (%d): restarting the DPB at the next IDR\n", *frames, rc);
			avc_dpb_restart();
			(*frames)++;
			return 0;
		}
		if (rc) {
			printf("avc: picture %u: DPB end failed (%d), nslots=%u outq=%u overflow=%d\n",
			       *frames, rc, g_nslots, g_dpb.outq_count, g_dpb.outq_overflow);
			printf("avc: failed picture: slot %u structure %d second %d idr %d nal_ref %u frame_num %u\n",
			       *slot, (int)g_dpb.cur_structure, (int)g_dpb.cur_second, (int)g_dpb.cur_idr,
			       (unsigned int)sr[0].nal_ref, (unsigned int)sr[0].sl.d.frame_num);
			for (unsigned int i = 0; i < g_dpb.nslots; i++) {
				const struct avc_dpb_store *st = &g_dpb.st[i];

				printf("avc:   slot %u used %d in_dpb %d output %d ref %d/%d poc %d/%d frame_num %u nonexist %d\n",
				       i, st->used, st->in_dpb, st->output, st->ref[0], st->ref[1], st->poc[0], st->poc[1],
				       st->frame_num, st->nonexisting);
			}
			dump_app_stats();
			hw_regs_dump("AVC DPB end failure");
			return 1;
		}
	}
	drain_output();
	(*frames)++;
	g_app.pictures++;
	return 0;
}

/* first slice after a new SPS: take the frame stores it needs, load the VLC table, start the DPB */
static int av_setup(int fd, struct sps *s, struct ali_ve_pool *pool)
{
	unsigned int rows = s->mbh * (s->frame_mbs_only ? 1 : 2), size, frame_mbs = s->mbw * rows;
	struct ali_ve_frames fr;

	size = s->d.max_dec_frame_buffering ? s->d.max_dec_frame_buffering : avc_dpb_size_from_level(s->level, frame_mbs);
	if (size < s->d.max_num_ref_frames)
		size = s->d.max_num_ref_frames;
	if (size < 1)
		size = 1;
	if (size > 16)
		size = 16;
	g_nslots = size + 1 + (disp_on ? 3 : 0);	/* display: the picture on screen, the deinterlacer's previous one, one queued */
	g_app.slots = g_nslots;
	g_vbv = ring_size();
	if (vmem_frames(fd, ALI_VE_CODEC_H264, s->mbw * 16, rows * 16, g_nslots, &fr))
		return 1;
	g_stride = fr.stride;
	g_new_stores = 1;
	if (g_nslots > fr.frames) {
		unsigned int keep = disp_on ? 2 : 0;	/* the stores the display holds are not the DPB's */

		g_nslots = fr.frames;
		if (s->d.max_num_ref_frames + 1 + keep > g_nslots) {
			printf("avc: %u reference frames do not fit in %u frame stores\n", s->d.max_num_ref_frames, g_nslots);
			return 1;
		}
		if (g_nslots < size + 1 + keep) {
			printf("avc: DPB of %u frames cut to %u (frame stores)\n", size, g_nslots - 1 - keep);
			s->d.max_dec_frame_buffering = g_nslots - 1 - keep;
		}
	}
	if (ioctl(fd, ALI_VE_IOCPOOL, pool) < 0) {
		perror("ALI_VE_IOCPOOL");
		return 1;
	}
	if (disp_on) {
		unsigned int sw, sh, w, h;
		struct disp_crop c;

		sps_sar(s, &sw, &sh);
		sps_crop(s, &w, &h, &c);
		disp_open(w, h, ALI_VPO_CODEC_H264, sw * c.w, sh * c.h, &c);	/* display aspect = SAR x the shown size */
	}
	/* The A54 firmware copies a table (A54_maincode.bin[0x7AB458 .. +0x191A0]) to the VE+0x58 region; measured
	   2026-12-07: not needed - with that region zeroed CAVLC, CABAC, 8x8, MBAFF and 1080i decode bit-exact (it is the
	   engine's own MB-neighbour scratch). */
	if (avc_dpb_init(&g_dpb, &s->d, g_nslots) == 0)
		g_dpb.conceal = es_ring;	/* live input: lost pictures are concealed, not a reason to stop */
	else {
		printf("avc: DPB init failed\n");
		return 1;
	}
	printf("avc: %u frame stores of 0x%x bytes, DPB %u frames, VBV 0x%x\n", g_nslots, g_stride, g_dpb.dpb_size, g_vbv);
	return 0;
}

/* the slice is the first of a new primary coded picture (7.4.1.2.4: any of these differs from the slice before;
   also first_mb_in_slice 0, as slices come in order here) */
static int new_picture(const struct slice *sl, unsigned int nal_ref)
{
	const struct avc_dpb_slice *d = &sl->d;
	unsigned int idr = (unsigned int)d->idr;
	int n = !g_prev.valid || sl->first_mb == 0 || sl->frame_num != g_prev.frame_num || sl->pps_id != g_prev.pps_id ||
		sl->field_pic != g_prev.field_pic || (sl->field_pic && sl->bottom != g_prev.bottom) ||
		(nal_ref != 0) != g_prev.ref || idr != g_prev.idr || (idr && d->idr_pic_id != g_prev.idr_pic_id) ||
		d->poc_lsb != g_prev.poc_lsb || d->delta_poc_bottom != g_prev.delta_poc_bottom ||
		d->delta_poc[0] != g_prev.delta_poc[0] || d->delta_poc[1] != g_prev.delta_poc[1];

	g_prev.valid = 1;
	g_prev.frame_num = sl->frame_num;
	g_prev.pps_id = sl->pps_id;
	g_prev.field_pic = sl->field_pic;
	g_prev.bottom = sl->bottom;
	g_prev.ref = nal_ref != 0;
	g_prev.idr = idr;
	g_prev.idr_pic_id = d->idr_pic_id;
	g_prev.poc_lsb = d->poc_lsb;
	g_prev.delta_poc_bottom = d->delta_poc_bottom;
	g_prev.delta_poc[0] = d->delta_poc[0];
	g_prev.delta_poc[1] = d->delta_poc[1];
	return n;
}

int avc_play(int fd)
{
	struct srec *sr = g_wk->sr;	/* avc_open() has been called */
	struct ali_ve_pool pool;
	size_t len = es_len;		/* the window end, reloaded after every refill */

	g_app.es_bytes = len;
	g_pipe.fd = fd;
	struct sps s = { 0 };
	struct pps **ppss = g_wk->ppss;		/* every PPS seen, by id (allocated on demand) */
	unsigned int ns = 0, slot = 0, frames = 0;
	struct slice sl;
	size_t at, next, pic_at = 0, pic_end = 0;

	int ready = 0, sps_bad = 0, newpic;

	/* the ring: the next AU's start code follows the picture (the engine ends its last slice there) */
#define FLUSH() do { \
		if (flush_picture(fd, es + pic_at, pic_end - pic_at + 4, sr, ns, &s, &pool, &frames, &slot)) \
			return 1; \
		ns = 0; \
	} while (0)
	at = 0;
	for (;;) {
		size_t nlen, rlen = 0, i;

		/* streaming: extend the window before looking for the next start code */
		if (avc_refill(&at, &pic_at, &pic_end, ns != 0))
			return 1;
		len = es_len;
		uint8_t *rbsp = g_wk->rbsp;
		unsigned int *gone = g_wk->gone;
		unsigned int taken = 0;
		struct bitrd b;
		unsigned int nal_type, nal_ref;

		while (at + 3 < len && !(es[at] == 0 && es[at + 1] == 0 && es[at + 2] == 1))
			at++;
		if (at + 3 >= len) {
			if (es_ring && !es_eof) {
				if (es_seg_closed) {	/* the producer went back to the ring start: the picture ends here */
					if (ns)
						FLUSH();
					pipe_drain();	/* the jump gives the whole old segment back */
					if (ring_jump(&at))
						break;
				} else {
					pipe_drain();	/* nothing to parse: what is decoded goes on screen */
					ring_wait();
				}
				continue;
			}
			if (!es_eof)
				continue;	/* window ended mid start code: refill and rescan */
			break;
		}
		next = at + 3;
		while (next + 3 < len && !(es[next] == 0 && es[next + 1] == 0 && es[next + 2] == 1))
			next++;
		if (next + 3 >= len) {
			if (es_ring && !es_eof && !es_seg_closed) {
				ring_wait();	/* the NAL is not complete yet */
				continue;
			}
			if (!es_eof && !es_ring)
				continue;	/* the NAL may continue beyond the window */
			next = len;		/* the last NAL runs to the end of the stream / segment */
		}
		nal_type = es[at + 3] & 0x1F;
		nal_ref = (es[at + 3] >> 5) & 3;
		nlen = next - at;
		if (nal_type != 1 && nal_type != 5) {
			if (ns)
				FLUSH();		/* the picture ended: parameter sets etc. may change what follows */
		}
		if (nlen >= g_vbv - 4096) {
			fprintf(stderr, "avc: NAL of %zu bytes does not fit the %u byte VBV: skipped\n", nlen, g_vbv);
			goto advance;
		}
		if (nlen < 4)
			goto advance;
		for (i = 0; i < nlen && rlen < RBSP_MAX; i++) {	/* only the header is parsed: a long slice is cut here */
			if (i >= 4 && es[at + i] == 3 && !es[at + i - 1] && !es[at + i - 2]) {
				taken++;
				continue;	/* emulation prevention */
			}
			gone[rlen] = taken;
			rbsp[rlen++] = es[at + i];
		}
		b.p = rbsp + 4;			/* start code + NAL header excluded */
		b.len = rlen > 4 ? rlen - 4 : 0;
		b.bit = 0;
		b.err = b.bad = 0;
		if (nal_type == 7) {
			struct sps *t = &g_wk->sps_new, *last = &g_wk->sps_last;

			if (parse_sps(&b, t) || b.bad) {
				/* not decodable here (size, format) or broken: its pictures are not decoded */
				if (!sps_bad)
					printf("avc: SPS not supported (%ux%u MB, chroma %u): its pictures are skipped\n", t->mbw,
					       t->mbh, t->chroma);
				sps_bad = 1;
				g_wait_idr = 1;
				goto advance;
			}
			sps_bad = 0;
			avc_info(t);		/* (an event only when what it reports changed) */
			if (s.mbw && !memcmp(t, last, offsetof(struct sps, vi)))
				goto advance;	/* broadcasts repeat it before every I picture */
			printf("avc: SPS %ux%u (%ux%u MB) level %u chroma %u\n", t->w, t->h, t->mbw, t->mbh, t->level, t->chroma);
			if (ready) {
				/* another SPS in the stream (a new programme, a splice): what the old one set up goes, the frame
				   stores and the DPB are set up again from the next slice, decoding starts at an IDR / I picture */
				printf("avc: the SPS changed: frame stores and DPB set up again\n");
				pipe_drain();
				avc_dpb_flush(&g_dpb);
				drain_output();
				if (disp_on)
					disp_drain();
				ready = 0;
				g_wait_idr = 1;
			}
			*last = *t;
			s = *t;
			goto advance;
		}
		if (nal_type == 6) {
			if (s.mbw && !s.frame_mbs_only) {
				int ps = parse_sei_pic_struct(&b, &s);

				if (ps >= 0)
					g_sei_pic_struct = ps;
			}
			goto advance;
		}
		if (nal_type == 8) {
			struct pps np = { 0 };
			int id = parse_pps(&b, &np, &s);

			/* (the picture being collected went out above: its slices' PPS pointers do not see this one) */
			if (id >= 0 && !b.bad && (ppss[id] || (ppss[id] = malloc(sizeof(np)))))
				*ppss[id] = np;
			goto advance;
		}
		if (nal_type != 1 && nal_type != 5)
			goto advance;
		if (!s.mbw || sps_bad || parse_slice(&b, &s, ppss, nal_type, nal_ref, &sl) || b.bad)
			goto advance;
		if (sl.redundant)			/* redundant slices are not decoded */
			goto advance;
		newpic = new_picture(&sl, nal_ref);
		if (newpic) {
			g_skip_pic = 0;
			if (g_wait_idr == 1) {
				if (nal_type == 5 || (sl.type == 2 && nal_ref))
					g_wait_idr = nal_type == 5 ? 0 : 2;
				else
					g_skip_pic = 1;
			} else if (g_wait_idr == 2) {
				if (sl.type == 1)
					g_skip_pic = 1;
				else if (sl.type == 0)
					g_wait_idr = 0;
			}
			if (s.frame_mbs_only)
				lean_picture(at);
			if (!g_skip_pic && !nal_ref) {
				if (g_late_field >= 0 && sl.field_pic && sl.frame_num == (unsigned int)g_late_field) {
					g_skip_pic = 1;		/* the second field of a skipped first one */
					g_late_field = -1;
				} else if (g_dpb.pend < 0 && picture_late(at, s.frame_mbs_only)) {	/* never the second field of a decoded first */
					g_skip_pic = 1;
					g_late_field = sl.field_pic ? (int)sl.frame_num : -1;
				} else {
					g_late_field = -1;
				}
			}
		}
		if (g_skip_pic)
			goto advance;
		if (!ready) {
			if (av_setup(fd, &s, &pool))
				return 1;
			ready = 1;
		}
		if (ns >= MAX_SLICES && !newpic) {
			/* more slices than sr[] holds: the picture is not decoded (in pieces it would be decoded wrong and the
			   pieces would go to the DPB as pictures of their own); a lost reference restarts at an IDR / I */
			if (!g_split_drops++)
				fprintf(stderr, "avc: picture %u has more than %u slices: not decoded\n", frames, MAX_SLICES);
			if (sr[0].nal_ref)
				avc_dpb_restart();
			ns = 0;
			g_skip_pic = 1;
			goto advance;
		}
		if (ns && newpic)
			FLUSH();
		if (ns && (pic_end - pic_at) + nlen + 4 > g_vbv - 4096) {
			/* the picture does not fit the VBV: what is collected is decoded, the rest of it is skipped (started
			   anew, the remaining slices would enter the DPB as another picture of the same frame_num) */
			if (!g_oversize_drops++)
				fprintf(stderr, "avc: picture %u is larger than the %u byte VBV: its last slices are skipped\n",
					frames, g_vbv - 4096);
			FLUSH();
			g_skip_pic = 1;
			goto advance;
		}
		if (!ns)
			pic_at = at;
		{
		/* slice data start counted from the start of the VBV copy, in the stream's own (escaped) bytes: start code
		   (3) + NAL header (1) + the header's bits; the engine ends the slice at the next start code, which is
		   copied along (4 bytes) */
		unsigned int ri = 4 + (sl.data_bit >> 3);
		struct srec *r = &sr[ns++];

		r->sl = sl;
		r->nal_ref = nal_ref;
		r->pps = ppss[sl.pps_id];	/* stays: a new PPS ends the picture before it is stored */
		r->off = at - pic_at;
		r->first_bit = (unsigned int)(r->off * 8) +
			       (4 + (sl.data_bit >> 3) + (ri < rlen ? gone[ri] : taken)) * 8 + (sl.data_bit & 7);
		r->give = (unsigned int)nlen + 4;
		pic_end = next;
		}
advance:
		at = next;
	}
	if (ns)
		FLUSH();
	if (ready) {
		pipe_drain();
		avc_dpb_flush(&g_dpb);
		drain_output();
		if (disp_on)
			disp_drain();
	}
	printf("avc: %u pictures decoded", frames);
	if (g_late_skips)
		printf(", %u late non-reference pictures skipped", g_late_skips);
	if (g_lean.skips)
		printf(", %u non-reference pictures skipped (low reserve)", g_lean.skips);
	if (g_split_drops)
		printf(", %u pictures of more than %u slices not decoded", g_split_drops, MAX_SLICES);
	if (g_oversize_drops)
		printf(", %u pictures larger than the VBV cut", g_oversize_drops);
	printf("\n");
	dump_app_stats();
	return 0;
}
