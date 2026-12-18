/* AVC (H.264) Annex-B parser for the ALi VE, HW version 2 (C3503D).
 * Builds register writes consumed by ALI_VE_IOCAVC.  Scope: 4:2:0, 8 bit,
 * progressive, IDR pictures (a -g 1 test stream); P/B and DPB are TODO.
 */
#include <errno.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "ali-ve.h"
#include "ali-vpo.h"
#include "disp.h"
#include "ring.h"
#include "avc_dpb.h"
#include "hwdbg.h"
unsigned long us_now(void);
extern uint8_t *es;
extern size_t es_len;
extern FILE *es_fp;
extern int es_eof;
int avc_refill(size_t *at, size_t *pic_at, size_t *pic_end, int pending);

static struct avc_dpb g_dpb;
static uint8_t *vbv_map;		/* /dev/alive mmap: the pool VBV itself, written by userspace with zero copy */

/* application-level counters (printed with AVC_STATS=1 and on failure) */
static struct {
	unsigned long pictures, runs, records;
	unsigned long engine_us, wall_us;
	unsigned long es_bytes, slots;
} g_app;

static void dump_app_stats(void)
{
	struct avc_dpb_stats ds;

	avc_dpb_get_stats(&g_dpb, &ds);
	printf("stats: pictures=%lu runs=%lu records=%lu engine=%lums wall=%lums es=%luB slots=%lu\n",
	       g_app.pictures, g_app.runs, g_app.records, g_app.engine_us / 1000, g_app.wall_us / 1000,
	       g_app.es_bytes, g_app.slots);
	printf("stats: dpb alloc %lu/%lu ok/fail, free %lu, store %lu (direct %lu bump %lu fail %lu), "
	       "bump %lu/%lu ok/fail, enqueue %lu (overflow %lu), slide %lu (unmark %lu), output %lu\n",
	       ds.alloc_ok, ds.alloc_fail, ds.free_calls, ds.store_calls, ds.store_direct, ds.store_bump,
	       ds.store_fail, ds.bump_ok, ds.bump_fail, ds.enqueue_calls, ds.enqueue_overflow,
	       ds.slide_calls, ds.slide_unmarks, ds.output_pops);
	disp_print_status();
	fflush(stdout);
}

#define MAX_W	512
#define VBV_MAX		0x12C000	/* upper clamp: the pool VBV holds one access unit at a time on this path (MPEG-2 MP@HL VBV, 0x12A800) */
#define VBV_MIN		0x40000
/* after a DPB failure (lost pictures) decoding starts again at a random access point: broadcast H.264 often has no IDR
 * at all, only I pictures with a recovery point SEI, so 1 = wait for an IDR or a reference I picture, 2 = skip the
 * leading B pictures after it (open GOP: they reference the GOP before) until the first P */
static int g_wait_idr;
static int g_skip_pic;			/* the picture being parsed is skipped (decided on its first slice) */
static int g_late_field = -1;		/* frame_num of a skipped late first field: its second field goes too */
static unsigned int g_late_skips;	/* non-reference pictures skipped because their time had passed */

/* pts sync: a non-reference picture whose time has already passed is not decoded (the engine catches up) */
static int picture_late(size_t at)
{
	uint64_t pts;
	int64_t clk;

	if (!es_ring || !disp_sync || !ring_pts(at, &pts) || (clk = disp_clock()) < 0)
		return 0;
	/* decoding is paced by the frame stores, so a picture is often decoded just as it falls due: a little late the
	 * display still shows it (one field later); skipping it only pays once it is a whole frame behind */
	{
		int64_t ahead = (int64_t)(((pts - (uint64_t)clk) & 0x1FFFFFFFFULL) << 31) >> 31;

		if (getenv("AVC_LATEDBG"))
			printf("avc: non-reference picture pts %llu, %lld ticks ahead of the clock, held %#x\n",
			       (unsigned long long)pts, (long long)ahead, disp_held);
		return ahead < -(int64_t)disp_frame_ticks;
	}
}
static unsigned int g_pic_off;		/* VBV offset of the picture being decoded (ring mode; 0: copied to the VBV start) */
static uint64_t g_pts[64];		/* pts of decoded picture n at [n % 64], for the display */
static uint8_t g_has_pts[64];
static uint64_t g_pes_id, g_pes_pts, g_pes_au[64];	/* the AU record whose pts was last handed to a picture (g_pes_au[n]: that of picture n) */
static unsigned int g_pes_frames;	/* frames started since then */
static int g_pes_valid;
static unsigned int g_vbv = VBV_MAX;	/* VBV bytes in use: VBV_MAX until the SPS is known, then vbv_for() */

struct br {
	const uint8_t *p;
	size_t len, bit;
};

/* more_rbsp_data(): is there another syntax element before the rbsp_stop_one_bit (the last 1 bit of the payload)? */
static int more_rbsp_data(const struct br *b)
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

static unsigned int u(struct br *b, int n)
{
	unsigned int v = 0;

	while (n-- > 0) {
		v <<= 1;
		if (b->bit >> 3 < b->len)
			v |= (b->p[b->bit >> 3] >> (7 - (b->bit & 7))) & 1;
		b->bit++;
	}
	return v;
}

static unsigned int ue(struct br *b)
{
	unsigned int z = 0;

	while (u(b, 1) == 0 && z < 32)
		z++;
	return z ? ((1u << z) - 1) + u(b, (int)z) : 0;
}

static int se(struct br *b)
{
	unsigned int v = ue(b);

	return (v & 1) ? (int)((v + 1) / 2) : -(int)(v / 2);
}

struct sps {
	unsigned int w, h, mbw, mbh, frame_mbs_only, mbaff, direct8x8, chroma, level;
	unsigned int log2_frame, log2_poc, poc_type;
	struct avc_dpb_sps d;		/* what the DPB needs */
	int has_matrix;			/* seq_scaling_matrix_present_flag */
	uint8_t sl[8][64];		/* effective scaling lists (zig-zag order, after fall-back rule A) */
};

struct pps {
	unsigned int sps, entropy, bottom_poc, l0, l1, wp, bipred, qp, chroma_off, chroma_off2;
	unsigned int deblock, constrained, redundant, t8x8;
	int has_matrix;			/* the engine needs the matrices written (SPS or PPS carries some) */
	uint8_t sl[8][64];		/* effective scaling lists, zig-zag order */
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
static int read_list(struct br *b, uint8_t *dst, unsigned int size)
{
	int last = 8, next = 8, use_default = 0;

	for (unsigned int j = 0; j < size; j++) {
		if (next) {
			next = (last + se(b) + 256) % 256;
			use_default = j == 0 && next == 0;
		}
		dst[j] = (uint8_t)(next ? next : last);
		last = dst[j];
	}
	return use_default;
}

/* The scaling matrix of an SPS (n = 8) or PPS (n = 6 + 2 * transform_8x8_mode): lists that are not present follow the
 * fall-back rules (7.4.2.1.1 Table 7-2): lists 0/3/6/7 take 'fb' (rule B: the SPS lists) or the default lists (rule A),
 * the others the list before them. Lists past n (the 8x8 lists without transform_8x8_mode) follow the same rule. */
static void parse_matrix(struct br *b, unsigned int n, int chroma444, uint8_t out[8][64], const uint8_t (*fb)[64])
{
	for (unsigned int i = 0; i < 8; i++) {
		unsigned int size = i < 6 ? 16 : 64;

		if (i < n && u(b, 1)) {
			if (read_list(b, out[i], size))
				default_list(i, out[i]);
		} else if (i == 0 || i == 3 || i == 6 || i == 7) {
			if (fb)
				memcpy(out[i], fb[i], size);
			else
				default_list(i, out[i]);
		} else {
			memcpy(out[i], out[i - 1], size);
		}
	}
	if (chroma444)			/* 4:4:4 lists 8..11 are not supported: read and drop them */
		for (unsigned int i = 8; i < n && i < 12; i++)
			if (u(b, 1)) {
				uint8_t dummy[64];

				read_list(b, dummy, 64);
			}
}

static void skip_hrd(struct br *b)
{
	unsigned int n = ue(b) + 1;

	u(b, 4); u(b, 4);
	for (unsigned int i = 0; i < n && i < 32; i++) {
		ue(b); ue(b); u(b, 1);
	}
	u(b, 5); u(b, 5); u(b, 5); u(b, 5);
}

/* VUI up to bitstream_restriction: only max_dec_frame_buffering is wanted (DPB size) */
static void parse_vui(struct br *b, struct sps *s)
{
	int hrd = 0;

	if (u(b, 1) && u(b, 8) == 255) {	/* aspect_ratio_info_present, idc, extended sar */
		u(b, 16); u(b, 16);
	}
	if (u(b, 1))
		u(b, 1);			/* overscan */
	if (u(b, 1)) {				/* video_signal_type */
		u(b, 3); u(b, 1);
		if (u(b, 1)) {
			u(b, 8); u(b, 8); u(b, 8);
		}
	}
	if (u(b, 1)) {				/* chroma_loc_info */
		ue(b); ue(b);
	}
	if (u(b, 1)) {				/* timing_info */
		u(b, 32); u(b, 32); u(b, 1);
	}
	if (u(b, 1)) {				/* nal_hrd */
		skip_hrd(b);
		hrd = 1;
	}
	if (u(b, 1)) {				/* vcl_hrd */
		skip_hrd(b);
		hrd = 1;
	}
	if (hrd)
		u(b, 1);			/* low_delay_hrd_flag */
	u(b, 1);				/* pic_struct_present_flag */
	if (u(b, 1)) {				/* bitstream_restriction_flag */
		u(b, 1); ue(b); ue(b); ue(b); ue(b);
		ue(b);				/* max_num_reorder_frames */
		s->d.max_dec_frame_buffering = ue(b);
	}
}

static int parse_sps(struct br *b, struct sps *s)
{
	unsigned int profile = u(b, 8);

	u(b, 8);			/* constraint flags + reserved */
	s->level = u(b, 8);
	ue(b);				/* seq_parameter_set_id */
	if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
	    profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
	    profile == 128 || profile == 138 || profile == 139 || profile == 134) {
		s->chroma = ue(b);
		if (s->chroma == 3)
			u(b, 1);	/* separate_colour_plane_flag */
		ue(b);			/* bit_depth_luma_minus8 */
		ue(b);			/* bit_depth_chroma_minus8 */
		u(b, 1);		/* qpprime_y_zero_transform_bypass_flag */
		if (u(b, 1)) {			/* seq_scaling_matrix_present_flag */
			s->has_matrix = 1;
			parse_matrix(b, s->chroma != 3 ? 8 : 12, s->chroma == 3, s->sl, NULL);
		}
	} else
		s->chroma = 1;
	s->log2_frame = ue(b) + 4;
	s->poc_type = ue(b);
	s->d.log2_max_frame_num = s->log2_frame;
	s->d.poc_type = s->poc_type;
	if (s->poc_type == 0) {
		s->log2_poc = ue(b) + 4;
		s->d.log2_max_poc_lsb = s->log2_poc;
	} else if (s->poc_type == 1) {
		s->d.delta_pic_order_always_zero = (int)u(b, 1);
		s->d.offset_for_non_ref_pic = se(b);
		s->d.offset_for_top_to_bottom_field = se(b);
		s->d.num_ref_frames_in_poc_cycle = ue(b);
		for (unsigned int i = 0; i < s->d.num_ref_frames_in_poc_cycle && i < 256; i++)
			s->d.offset_for_ref_frame[i] = se(b);
	}
	s->d.max_num_ref_frames = ue(b);
	s->d.gaps_in_frame_num_allowed = (int)u(b, 1);
	s->mbw = ue(b) + 1;
	s->mbh = ue(b) + 1;
	s->frame_mbs_only = u(b, 1);
	if (!s->frame_mbs_only)
		s->mbaff = u(b, 1);
	s->direct8x8 = u(b, 1);
	if (u(b, 1)) {			/* frame_cropping_flag */
		ue(b); ue(b); ue(b); ue(b);
	}
	s->d.frame_mbs_only = s->frame_mbs_only;
	s->d.mb_adaptive_frame_field = s->mbaff;
	s->d.pic_width_mbs = s->mbw;
	s->d.pic_height_map_units = s->mbh;
	s->d.level_idc = s->level;
	s->d.max_dec_frame_buffering = 0;
	if (u(b, 1))			/* vui_parameters_present_flag */
		parse_vui(b, s);
	s->w = s->mbw * 16;
	s->h = s->mbh * 16 * (s->frame_mbs_only ? 1 : 2);
	return 0;
}

static int parse_pps(struct br *b, struct pps *p, const struct sps *s)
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
	p->wp = u(b, 1);
	p->bipred = u(b, 2);
	p->qp = (unsigned int)(26 + se(b));	/* pic_init_qp */
	se(b);				/* pic_init_qs_minus26 */
	p->chroma_off = (unsigned int)se(b);
	p->deblock = u(b, 1);
	p->constrained = u(b, 1);
	p->redundant = u(b, 1);
	p->t8x8 = 0;
	p->chroma_off2 = p->chroma_off;
	p->has_matrix = s->has_matrix;
	memcpy(p->sl, s->sl, sizeof(p->sl));	/* no PPS matrix: the SPS one (or flat) */
	if (more_rbsp_data(b)) {
		p->t8x8 = u(b, 1);		/* transform_8x8_mode_flag */
		if (u(b, 1)) {			/* pic_scaling_matrix_present_flag */
			p->has_matrix = 1;
			parse_matrix(b, 6 + (s->chroma != 3 ? 2u : 6u) * p->t8x8, s->chroma == 3, p->sl,
				     s->has_matrix ? s->sl : NULL);
		}
		p->chroma_off2 = (unsigned int)se(b);
	}
	return (int)id;
}

static int parse_slice(struct br *b, const struct sps *s, struct pps *const *ppss,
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
			sl->ovr_l0 = ue(b);
			d->num_ref_idx_active[0] = sl->ovr_l0 + 1;
			if (sl->type == 1) {
				sl->ovr_l1 = ue(b);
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
	sl->qp = (int)p->qp + se(b);		/* 26 + pic_init_qp_minus26 + slice_qp_delta */
	if (p->deblock) {
		sl->deblock = ue(b);		/* disable_deblocking_filter_idc */
		if (sl->deblock != 1) {
			sl->alpha = se(b);	/* slice_alpha_c0_offset_div2 */
			sl->beta = se(b);
		}
	}
	if (p->entropy)				/* cabac_alignment_one_bit */
		b->bit = (b->bit + 7) & ~7u;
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
	size_t off;		/* start code offset from the picture start */
	unsigned int first_bit;	/* data start, bits from the picture start (escaped bytes) */
	unsigned int give;	/* NAL bytes the engine may read (with the next start code) */
	unsigned int nrec;	/* reference list records (+0x40) of this slice */
	uint32_t rec[32];
};

/* buffer table items 0..2 of the frame stores: POC top / bottom, structure and marking */
struct tabent { unsigned int slot, i0, i1, i2; };
struct pictab { unsigned int n; struct tabent e[AVC_DPB_MAX_SLOTS]; };

static unsigned int g_stride;		/* bytes between frame stores (luma + chroma tiles, 4 KiB aligned) */
static unsigned int g_nslots;
#define AVC_FRAME_SLOT 0x300000U	/* the kernel's ALI_FRAME_SIZE: one slot is sized for 1920x1088 */
#define AVC_FRAME_SLOTS 8u		/* the kernel's ALI_NFRAMES */

/* one srec is ~4 KiB (struct slice with the mmco/mod/weight tables): 256 of them were a 1 MiB .bss, which the no-MMU exec
 * cannot load as one block. 16 slices per picture cover the 1080i test stream (1 slice per picture). A picture with more
 * slices is split by FLUSH() below, which is wrong for decoding: it is reported. */
#define MAX_SLICES	16

/* registers of one slice, as the firmware writes them (A54 trace: every slice repeats the whole set, ends with waits + clear) */
static void build_slice(struct ali_ve_avc_write *w, unsigned int *nw, const struct sps *s, const struct pps *p,
			const struct srec *r, const struct ali_ve_pool *pool, unsigned int slot,
			const struct pictab *tab, unsigned int pic_end_bits, int full)
{
	const struct slice *sl = &r->sl;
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
	add(w, nw, 0x0C, (sl->ovr ? sl->ovr_l0 : p->l0) << 24 | (sl->ovr ? sl->ovr_l1 : p->l1) << 16 | sl->ovr << 12 |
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
		if (p->has_matrix) {
			/* docs/research/avc_a54_scaling.md: the 8 effective lists (4x4 x6, 8x8 x2), 8 / 32 words each, two raster-order
			   weights per word: list << 16 | (first word of a list: 0x100000) | w[2k] | w[2k+1] << 8 */
			static const uint8_t zz4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
			static const uint8_t zz8[64] = {
				0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
				12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
				35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
				58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

			for (unsigned int l = 0; l < 8; l++) {
				unsigned int cnt = l < 6 ? 16 : 64;
				const uint8_t *zz = l < 6 ? zz4 : zz8;
				uint8_t r[64];

				for (unsigned int k = 0; k < cnt; k++)
					r[zz[k]] = p->sl[l][k];
				for (unsigned int k = 0; k < cnt / 2; k++)
					add(w, nw, 0x18, l << 16 | (k == 0 ? 0x100000U : 0) | r[2 * k] | (unsigned int)r[2 * k + 1] << 8);
			}
		} else
			add(w, nw, 0x18, 0x00800000);	/* flat scaling matrices */
	}
	add(w, nw, 0x1C, ((unsigned int)sl->qp & 63) | (p->chroma_off & 63) << 8 | (p->chroma_off2 & 63) << 16);
	if (full) {
		add(w, nw, 0xE8, 20);
		add(w, nw, 0x80, 0x00006000U | (s->mbw << 16));	/* the firmware also sets b8: DView output, not wanted */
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
	if (getenv("AVC_WAIT2"))	/* the firmware follows with a mask-0 wait, value 0x836FFF00 (not verified on the box) */
		add(w, nw, 0x88 | ALI_VE_AVC_WAIT0, 0x836FFF00U);
	add(w, nw, 0x88, 5);		/* then clear the status (A54 H.264 HAL, h264_a54_hal.md) */
}

/* AVC_SERVE=port: test aid. Waits for one client; then sends every decoded frame store ('P' records) and every
 * picture leaving the DPB ('O' records), so the host can check all pictures in one run. */
static int g_srv = -1, g_mem = -1;
static uint64_t g_frames_phys;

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
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((unsigned short)atoi(getenv("AVC_SERVE"))) };
	int one = 1, l = socket(AF_INET, SOCK_STREAM, 0);

	setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof(a)) || listen(l, 1)) {
		perror("AVC_SERVE");
		return;
	}
	printf("avc: serving on port %s\n", getenv("AVC_SERVE"));
	fflush(stdout);
	g_srv = accept(l, NULL, NULL);
	close(l);
	g_mem = open("/dev/mem", O_RDONLY);
}

/* the slice header is parsed from the unescaped bytes: weighted-prediction tables, reordering and MMCO lists are the
   biggest parts of it (a few hundred bytes at most); the rest of a slice is the hardware's */
#define RBSP_MAX 2048

static void srv_picture(unsigned int slot, int poc, const struct sps *s)
{
	uint32_t h[8] = { 0x50564341, (uint32_t)g_dpb.st[slot].user, slot, g_stride, (uint32_t)poc, s->w, s->h, 0 };
	uint8_t buf[4096];
	uint64_t at = g_frames_phys + (uint64_t)slot * g_stride;

	if (g_srv < 0 || g_mem < 0)
		return;
	srv_send(h, sizeof(h));
	for (unsigned int done = 0; done < g_stride && g_srv >= 0;) {
		unsigned int n = g_stride - done > sizeof(buf) ? (unsigned int)sizeof(buf) : g_stride - done;
		ssize_t r = pread(g_mem, buf, n, (off_t)(at + done));

		if (r <= 0)
			memset(buf, 0, n), r = n;
		srv_send(buf, (size_t)r);
		done += (unsigned int)r;
	}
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

/* display of decoded pictures (M2V_DISPLAY=1, tsplay): disp.c */
static void vpo_show(const struct avc_dpb_out *o)
{
	unsigned int flags = 0;

	if (!disp_on)
		return;
	if (o->structure == AVC_FRAME)
		flags = ALI_VPO_PROGRESSIVE;
	else if (o->structure == AVC_BOTTOM)
		flags = ALI_VPO_BFF;
	disp_show((unsigned int)o->slot, flags, 2, g_has_pts[o->user % 64], g_pts[o->user % 64]);
	if (getenv("AVC_VPODBG") && !((unsigned int)o->user % 20)) {
		uint32_t ctrl = hw_vpo_ctrl();

		printf("avc: VPO VP_CTRL=%08x fetch=%u (0=BOB 1=WEAVE 2=MAF)\n", ctrl, HW_FETCH(ctrl));
	}
}

static void drain_output(void)
{
	struct avc_dpb_out o;

	while (avc_dpb_output(&g_dpb, &o)) {
		uint32_t h[8] = { 0x4F564341, (uint32_t)o.user, (uint32_t)o.slot, 0, (uint32_t)o.poc, 0, 0, 0 };

		if (!disp_sync)
			printf("avc: output picture %lu slot %d poc %d\n", o.user, o.slot, o.poc);
		vpo_show(&o);
		srv_send(h, sizeof(h));
	}
}

/* live input lost pictures: output what the DPB holds, start it over, decode again from the next IDR */
static void avc_dpb_restart(void)
{
	struct avc_dpb_sps sps = g_dpb.sps;	/* avc_dpb_init clears the DPB it is given */

	avc_dpb_flush(&g_dpb);
	drain_output();
	avc_dpb_init(&g_dpb, &sps, g_nslots);
	g_dpb.conceal = es_ring;
	g_wait_idr = 1;
}

/* decode one picture: all its slices go to the engine in as few queue runs as the 496 record limit allows */
static int flush_picture(int fd, const uint8_t *pic, size_t piclen, struct srec *sr, unsigned int ns,
			 const struct sps *s, const struct pps *p, const struct ali_ve_pool *pool,
			 const struct ali_ve_alloc *alloc, unsigned int *frames, unsigned int *slot)
{
	static struct ali_ve_avc_write w[MAX_W];
	static struct ali_ve_avc_write blk[MAX_W];
	unsigned int k = 0, passes = 0, nw;
	unsigned long t0, dt, total = 0;
	int trim = getenv("AVC_TRIM") != NULL;
	static struct pictab tab;
	int pic_complete = 1;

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
			g_dpb.held = disp_held;
			if (avc_dpb_can_begin(&g_dpb))
				break;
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
			disp_reap(100);
		}
		rc = avc_dpb_begin(&g_dpb, &sr[0].sl.d, *frames, &dp);
		if (rc != -ENOSPC || !es_ring || tries >= 16 || g_dpb.cur != -1 || (!g_dpb.outq_count && !disp_held))
			break;
		drain_output();
	}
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
		pic_complete = dp.structure == AVC_FRAME || dp.second_field;
		make_tab(&tab, &g_dpb, &dp, sr[0].nal_ref != 0);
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

				/* TEST ONLY (AVC_NOSELF): a reference to the slot being decoded becomes "no reference" */
				if (getenv("AVC_NOREFS") && g_dpb.cur_second)	/* TEST ONLY: second field without any reference */
					v = 0x80000000U | (i & 0xFF) << 16;
				if (getenv("AVC_NOSELF") &&
				    ((i < l.n[0] && l.ref[0][i].slot == (int)*slot) || (i < l.n[1] && l.ref[1][i].slot == (int)*slot)))
					v = 0x80000000U | (i & 0xFF) << 16;
				sr[k].rec[sr[k].nrec++] = v;
			}
			if (sr[k].sl.weighted && getenv("AVC_WDUMP")) {
				const struct slice *q = &sr[k].sl;

				printf("avc: pic %u slice %u type %u weights denom %u/%u:", *frames, k, q->type, q->wt.ldenom, q->wt.cdenom);
				for (unsigned int ll = 0; ll < (q->type == 1 ? 2u : 1u); ll++)
					for (unsigned int ii = 0; ii < q->d.num_ref_idx_active[ll]; ii++)
						printf(" L%u[%u]=%s w%d o%d%s", ll, ii, q->wt.e[ll][ii].lf ? "Y" : "-", q->wt.e[ll][ii].lw,
						       q->wt.e[ll][ii].lo, q->wt.e[ll][ii].cf ? " C" : "");
				printf("\n");
			}
		}
	}
	if (es_ring) {
		/* ring: the picture is already in the VBV (SGDMA-written, caches invalidated by the kernel) */
		g_pic_off = (unsigned int)(pic - es);
	} else {
		/* zero copy: write the AU straight into the mapped pool VBV, then only flush the caches for the engine */
		g_pic_off = 0;
		memcpy(vbv_map, pic, piclen);
		if (ioctl(fd, ALI_VE_IOCVBVFLUSH, &(struct ali_ve_stream){ .len = (unsigned int)piclen }) < 0) {
			perror("ALI_VE_IOCVBVFLUSH");
			return 1;
		}
	}
	t0 = us_now();
	while (k < ns) {
		struct ali_ve_status st;
		int r, first_in_pass = 1;
		unsigned int n0 = k;

		nw = 0;
		if (!*frames && !k) {		/* the firmware starts the first picture with luma/chroma of every slot */
			for (unsigned int j = 0; j < alloc->frames; j++) {
				unsigned int yk = (unsigned int)(pool->frames + j * pool->frame_size);

				add(w, &nw, 0x44, 0x80000000U | j << 8 | 3); add(w, &nw, 0x48, yk);
				add(w, &nw, 0x44, 0x80000000U | j << 8 | 4);
				add(w, &nw, 0x48, yk + s->mbw * ((s->mbh * (s->frame_mbs_only ? 1 : 2) + 1) / 2) * 512);
			}
		}
		while (k < ns) {
			unsigned int nb = 0;

			build_slice(blk, &nb, s, p, &sr[k], pool, *slot, &tab, (unsigned int)(piclen * 8),
				    !(trim && !first_in_pass));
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
		if (getenv("AVC_DUMPW")) {	/* diagnosis: the exact records of this pass, one per line */
			printf("avc: dump picture %u structure %d second %d pass records %u | slice0 first_mb %u type %u nal %u "
			       "data_bit %u give %u off %zu\n", *frames, (int)g_dpb.cur_structure, (int)g_dpb.cur_second, nw,
			       sr[0].sl.first_mb, sr[0].sl.type, (unsigned int)sr[0].nal_ref, sr[0].sl.data_bit, sr[0].give, sr[0].off);
			for (unsigned int j = 0; j < nw; j++)
				printf("avc: dump %u.%u %03x %08x\n", *frames, j, w[j].offset, w[j].value);
		}
		{
			unsigned long t1 = us_now();

			r = ioctl(fd, ALI_VE_IOCAVC, &(struct ali_ve_avc){ .count = nw, .writes = (uint64_t)(uintptr_t)w });
			dt = us_now() - t1;
		}
		passes++;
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
		if (getenv("AVC_VERBOSE"))
			printf("avc: picture %u pass %u: slices %u..%u, %u records, %lu us\n", *frames, passes, n0, k - 1, nw, dt);
	}
	t0 = us_now() - t0;
	g_app.wall_us += t0;
	if (!disp_sync || getenv("AVC_VERBOSE"))
		printf("avc: picture %u: %u slices, %u run(s), engine run %lu us (total %lu us), slot %u\n", *frames, ns, passes, total, t0, *slot);
	if (pic_complete)		/* a frame, or the second field of a pair */
		srv_picture(*slot, (int)g_dpb.st[*slot].poc[0], s);
	{
		int rc = avc_dpb_end(&g_dpb, &sr[0].sl.d);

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

/* H.264 A.3.1: a primary coded picture has at most 384 * PicSizeInMbs / MinCR bytes (MinCR 4 for levels 3.1 .. 5.2, 2 otherwise;
 * the Max(PicSizeInMbs, fR * MaxMBPS) floor only matters below ~1500 MBs, where VBV_MIN covers it).  The engine also needs the
 * trailing start code (16 B) and the kernel keeps 4096 B free, so add a quarter of margin, round to 64 KiB and clamp. */
static unsigned int vbv_for(const struct sps *s)
{
	unsigned long mbs = (unsigned long)s->mbw * s->mbh * (s->frame_mbs_only ? 1 : 2);
	unsigned long mincr = s->level >= 31 && s->level <= 52 ? 4 : 2;
	unsigned long bytes = 384UL * mbs / mincr;

	bytes += bytes / 4 + 4096 + 16;
	bytes = (bytes + 0xFFFF) & ~0xFFFFUL;
	return bytes < VBV_MIN ? VBV_MIN : bytes > VBV_MAX ? VBV_MAX : (unsigned int)bytes;
}

/* first slice: size the frame stores from the SPS, allocate, load the VLC table, start the DPB */
static int av_setup(int fd, struct sps *s, struct ali_ve_alloc *alloc, struct ali_ve_pool *pool)
{
	unsigned int rows = s->mbh * (s->frame_mbs_only ? 1 : 2), luma, chroma, size, fit, frame_mbs = s->mbw * rows;

	luma = s->mbw * ((rows + 1) / 2) * 512;
	chroma = s->mbw * (((rows + 1) / 2 + 1) / 2) * 512;
	g_stride = (luma + chroma + 4095) & ~4095u;
	if (disp_on)
		g_stride = AVC_FRAME_SLOT;	/* /dev/alivpo shows slot n at n x ALI_FRAME_SIZE (and slots < ALI_NFRAMES only) */
	size = s->d.max_dec_frame_buffering ? s->d.max_dec_frame_buffering : avc_dpb_size_from_level(s->level, frame_mbs);
	if (size < s->d.max_num_ref_frames)
		size = s->d.max_num_ref_frames;
	if (size < 1)
		size = 1;
	if (size > 16)
		size = 16;
	g_nslots = size + 1 + (disp_on ? 3 : 0);	/* display: the picture on screen, the deinterlacer's previous one, one queued */
	g_app.slots = g_nslots;
	/* The kernel hands out 8 full-size (1080p) frame slots, 8 * ALI_FRAME_SIZE in one block; this code places the stores
	 * itself, g_stride apart, so a smaller picture gets as many stores as fit into that block when nothing is displayed
	 * (the engine only needs the addresses to lie in the video pool). */
	fit = AVC_FRAME_SLOTS * AVC_FRAME_SLOT / g_stride;
	if (fit > 17)
		fit = 17;
	if (g_nslots > fit) {
		g_nslots = fit;
		unsigned int keep = disp_on ? 2 : 0;	/* the stores the display holds are not the DPB's */

		if (s->d.max_num_ref_frames + 1 + keep > g_nslots) {
			printf("avc: %u reference frames do not fit in %u frame stores\n", s->d.max_num_ref_frames, g_nslots);
			return 1;
		}
		if (g_nslots < size + 1 + keep) {
			printf("avc: DPB of %u frames cut to %u (frame stores)\n", size, g_nslots - 1 - keep);
			s->d.max_dec_frame_buffering = g_nslots - 1 - keep;
		}
	}
	if (es_ring) {
		/* the caller allocated all the slots and the whole VBV before attaching the ring (ALLOC detaches it) */
		g_vbv = ring_size();
		*alloc = (struct ali_ve_alloc){ .width = s->w, .height = s->h, .frames = AVC_FRAME_SLOTS, .vbv_size = g_vbv };
		if (ioctl(fd, ALI_VE_IOCPOOL, pool) < 0) {
			perror("ALI_VE_IOCPOOL");
			return 1;
		}
	} else {
		g_vbv = vbv_for(s);
		*alloc = (struct ali_ve_alloc){ .width = s->w, .height = s->h, .frames = g_nslots > AVC_FRAME_SLOTS ? AVC_FRAME_SLOTS : g_nslots, .vbv_size = g_vbv };
		if (ioctl(fd, ALI_VE_IOCALLOC, alloc) < 0) {
			perror("ALI_VE_IOCALLOC");
			return 1;
		}
		if (ioctl(fd, ALI_VE_IOCPOOL, pool) < 0) {
			perror("ALI_VE_IOCPOOL");
			return 1;
		}
		/* no-MMU: mmap of /dev/alive returns the pool memory itself, so userspace can fill VBV without a copy */
		vbv_map = mmap(NULL, pool->vbv_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (vbv_map == MAP_FAILED) {
			perror("mmap /dev/alive VBV");
			return 1;
		}
	}
	if (disp_on)
		disp_open(s->mbw * 16, (2 - s->frame_mbs_only) * s->mbh * 16, ALI_VPO_CODEC_H264);
	/* The A54 firmware copies a table (A54_maincode.bin[0x7AB458 .. +0x191A0]) to the VE+0x58 region; measured
	   2026-12-07: not needed - with that region zeroed CAVLC, CABAC, 8x8, MBAFF and 1080i decode bit-exact (it is the
	   engine's own MB-neighbour scratch). */
	g_frames_phys = pool->frames;
	if (getenv("AVC_SERVE"))
		srv_open();
	if (avc_dpb_init(&g_dpb, &s->d, g_nslots) == 0)
		g_dpb.conceal = es_ring;	/* live input: lost pictures are concealed, not a reason to stop */
	else {
		printf("avc: DPB init failed\n");
		return 1;
	}
	printf("avc: %u frame stores of 0x%x bytes, DPB %u frames, VBV 0x%x\n", g_nslots, g_stride, g_dpb.dpb_size, g_vbv);
	return 0;
}

int avc_play(int fd)
{
	static struct srec sr[MAX_SLICES];
	struct ali_ve_pool pool;
	size_t len = es_len;		/* the window end, reloaded after every refill */

	g_app.es_bytes = len;
	struct sps s = { 0 };
	struct pps p = { 0 };			/* the PPS of the picture being collected (all its slices share it) */
	static struct pps *ppss[256];		/* every PPS seen, by id; kept across calls (allocated on demand) */
	unsigned int ns = 0, slot = 0, frames = 0;
	struct slice sl;
	size_t at, next, pic_at = 0, pic_end = 0;
	uint8_t *lastbuf = NULL;

	struct ali_ve_alloc alloc = { 0 };
	int ready = 0, stop = 0;
	unsigned long max_pics = getenv("AVC_MAX") ? strtoul(getenv("AVC_MAX"), NULL, 10) : 0;

#define FLUSH() do { \
		size_t pl = pic_end - pic_at; \
		const uint8_t *pd = es + pic_at; \
		if (pic_end + 4 <= len || es_ring) {	/* ring: the next AU (or the moved copy of it) follows */ \
			pl += 4; \
		} else {	/* end of stream: the engine ends a slice at a start code, so append one */ \
			static const uint8_t tail[16] = { 0, 0, 1, 9, 0xf0, 0, 0, 1, 9, 0xf0, 0, 0, 1, 9, 0xf0, 0 }; \
			uint8_t *tmp = malloc(pl + 16); \
			if (!tmp) \
				return 1; \
			memcpy(tmp, pd, pl); \
			memcpy(tmp + pl, tail, 16); \
			pd = tmp; \
			pl += 16; \
			lastbuf = tmp; \
		} \
		if (flush_picture(fd, pd, pl, sr, ns, &s, &p, &pool, &alloc, &frames, &slot)) \
			return 1; \
		free(lastbuf); \
		lastbuf = NULL; \
		ns = 0; \
		if (max_pics && frames >= max_pics) \
			stop = 1; \
	} while (0)
	at = 0;
	for (; !stop;) {
		size_t nlen, rlen = 0, i;

		/* streaming: extend the window before looking for the next start code */
		if (avc_refill(&at, &pic_at, &pic_end, ns != 0))
			return 1;
		len = es_len;
		static uint8_t rbsp[RBSP_MAX];
		static unsigned int gone[RBSP_MAX];	/* emulation prevention bytes removed before rbsp[i] */
		unsigned int taken = 0;
		struct br b;
		unsigned int nal_type, nal_ref;

		while (at + 3 < len && !(es[at] == 0 && es[at + 1] == 0 && es[at + 2] == 1))
			at++;
		if (at + 3 >= len) {
			if (es_ring && !es_eof) {
				if (es_seg_closed) {	/* the producer went back to the ring start: the picture ends here */
					if (ns)
						FLUSH();
					if (ring_jump(&at))
						break;
				} else {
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
		for (i = 0; i < nlen && rlen < sizeof(rbsp); i++) {	/* only the header is parsed: a long slice is cut here */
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
		if (getenv("AVC_HDR") && (nal_type == 7 || nal_type == 8)) {	/* diagnosis: parameter set bytes */
			printf("avc: ps at %zu nal %u len %zu bytes", at, nal_type, nlen);
			for (unsigned int q = 0; q < 48 && at + q < len; q++)
				printf(" %02x", es[at + q]);
			printf("\n");
		}
		if (nal_type == 7) {
			unsigned int ow = s.w, oh = s.h;

			parse_sps(&b, &s);
			if (s.w != ow || s.h != oh)	/* broadcasts repeat it before every I picture */
				printf("avc: SPS %ux%u (%ux%u MB) level %u chroma %u\n", s.w, s.h, s.mbw, s.mbh, s.level, s.chroma);
			goto advance;
		}
		if (nal_type == 8) {
			struct pps np = { 0 };
			int id = parse_pps(&b, &np, &s);

			if (id >= 0 && (ppss[id] || (ppss[id] = malloc(sizeof(np)))))
				*ppss[id] = np;		/* the picture being collected keeps its own copy (p) */
			goto advance;
		}
		if (nal_type != 1 && nal_type != 5)
			goto advance;
		if (!s.mbw || parse_slice(&b, &s, ppss, nal_type, nal_ref, &sl))
			goto advance;
		if (sl.redundant)			/* redundant slices are not decoded */
			goto advance;
		if (sl.first_mb == 0) {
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
			if (!g_skip_pic && !nal_ref) {
				if (g_late_field >= 0 && sl.field_pic && sl.frame_num == (unsigned int)g_late_field) {
					g_skip_pic = 1;		/* the second field of a skipped first one */
					g_late_field = -1;
				} else if (g_dpb.pend < 0 && picture_late(at)) {	/* never the second field of a decoded first */
					g_skip_pic = 1;
					g_late_skips++;
					g_late_field = sl.field_pic ? (int)sl.frame_num : -1;
				} else {
					g_late_field = -1;
				}
			}
		}
		if (g_skip_pic)
			goto advance;
		if (!ready) {
			if (av_setup(fd, &s, &alloc, &pool))
				return 1;
			ready = 1;
		}
		if (ns && ns >= MAX_SLICES && sl.first_mb != 0)
			fprintf(stderr, "avc: picture %u has more than %u slices: decoded as split pictures (WRONG)\n", frames, MAX_SLICES);
		if (ns && (sl.first_mb == 0 || ns >= MAX_SLICES || (pic_end - pic_at) + nlen + 4 > g_vbv - 4096))
			FLUSH();
		if (!ns) {
			pic_at = at;
			p = *ppss[sl.pps_id];		/* after the previous picture went out with its own */
		}
		if (getenv("AVC_HDR")) {	/* diagnosis: first bytes of each slice NAL, to parse its header independently */
			printf("avc: hdr at %zu nal %u ref %u data_bit %u bytes", at, nal_type, nal_ref, sl.data_bit);
			for (unsigned int q = 0; q < 48 && at + q < len; q++)
				printf(" %02x", es[at + q]);
			printf("\n");
		}
		{
		/* slice data start counted from the start of the VBV copy, in the stream's own (escaped) bytes: start code
		   (3) + NAL header (1) + the header's bits; the engine ends the slice at the next start code, which is
		   copied along (4 bytes) */
		unsigned int ri = 4 + (sl.data_bit >> 3);
		struct srec *r = &sr[ns++];

		r->sl = sl;
		r->nal_ref = nal_ref;
		r->off = at - pic_at;
		r->first_bit = (unsigned int)(r->off * 8) +
			       (4 + (sl.data_bit >> 3) + (ri < rlen ? gone[ri] : taken)) * 8 + (sl.data_bit & 7);
		r->give = (unsigned int)nlen + 4;
		pic_end = next;
		}
advance:
		at = next;
	}
	if (ns && !stop)
		FLUSH();
	if (ready) {
		avc_dpb_flush(&g_dpb);
		drain_output();
		if (disp_on)
			disp_drain();
	}
	printf("avc: %u pictures decoded", frames);
	if (g_late_skips)
		printf(", %u late non-reference pictures skipped", g_late_skips);
	printf("\n");
	dump_app_stats();
	if (getenv("AVC_REGS"))
		hw_regs_dump("AVC end of stream");
	return 0;
}
