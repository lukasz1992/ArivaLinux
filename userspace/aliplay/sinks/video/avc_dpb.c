/* H.264 DPB, see avc_dpb.h. Section numbers refer to ITU-T H.264 (clause 8.2 decoding process for POC,
 * reference picture management, C.4 bumping). No hardware access. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "avc_dpb.h"

#define UNUSED	0
#define SHORT	1
#define LONG	2

struct cand {			/* list candidate: store, parity (AVC_TOP/BOTTOM/FRAME), long-term flag */
	int s, f, lt;
};

static int imin(int a, int b) { return a < b ? a : b; }

/* AVC_DPBDBG=1: one line per allocation / release / bump / direct output on stderr. */
static int dpb_trace(void)
{
	static int t = -1;

	if (t < 0)
		t = getenv("AVC_DPBDBG") != NULL;
	return t;
}
#define DPBLOG(...) do { if (dpb_trace()) fprintf(stderr, "dpb: " __VA_ARGS__); } while (0)

void avc_dpb_get_stats(const struct avc_dpb *d, struct avc_dpb_stats *out)
{
	*out = d->dbg;
}

unsigned int avc_dpb_size_from_level(unsigned int level_idc, unsigned int frame_mbs)
{
	static const struct { unsigned int level, mbs; } t[] = {
		{ 9, 396 }, { 10, 396 }, { 11, 900 }, { 12, 2376 }, { 13, 2376 }, { 20, 2376 }, { 21, 4752 },
		{ 22, 8100 }, { 30, 8100 }, { 31, 18000 }, { 32, 20480 }, { 40, 32768 }, { 41, 32768 },
		{ 42, 34816 }, { 50, 110400 }, { 51, 184320 }, { 52, 184320 },
	};
	unsigned int mbs = 0;

	if (!frame_mbs)
		return 0;
	for (unsigned int i = 0; i < sizeof(t) / sizeof(t[0]); i++)
		if (t[i].level == level_idc)
			mbs = t[i].mbs;
	if (!mbs)
		return 0;
	mbs /= frame_mbs;
	return mbs > 16 ? 16 : mbs;
}

int avc_dpb_init(struct avc_dpb *d, const struct avc_dpb_sps *sps, unsigned int nslots)
{
	unsigned int frame_mbs, size;

	memset(d, 0, sizeof(*d));
	if (sps->log2_max_frame_num < 4 || sps->log2_max_frame_num > 16 || sps->poc_type > 2 ||
	    sps->num_ref_frames_in_poc_cycle > 255 || sps->max_num_ref_frames > 16)
		return -EINVAL;
	if (sps->poc_type == 0 && (sps->log2_max_poc_lsb < 4 || sps->log2_max_poc_lsb > 16))
		return -EINVAL;
	d->sps = *sps;
	frame_mbs = sps->pic_width_mbs * sps->pic_height_map_units * (sps->frame_mbs_only ? 1 : 2);
	size = sps->max_dec_frame_buffering ? sps->max_dec_frame_buffering :
	       avc_dpb_size_from_level(sps->level_idc, frame_mbs);
	if (size < sps->max_num_ref_frames)
		size = sps->max_num_ref_frames;
	if (size < 1)
		size = 1;
	if (size > 16)
		size = 16;
	if (nslots < size + 1 || nslots > AVC_DPB_MAX_SLOTS)
		return -EINVAL;
	d->dpb_size = size;
	d->nslots = nslots;
	d->max_frame_num = 1u << sps->log2_max_frame_num;
	d->max_poc_lsb = sps->poc_type == 0 ? 1u << sps->log2_max_poc_lsb : 0;
	d->max_lt_idx = -1;
	d->cur = -1;
	d->pend = -1;
	return 0;
}

/* ---- helpers ---- */

static int frame_poc(const struct avc_dpb_store *s)
{
	if (s->present[0] && s->present[1])
		return imin(s->poc[0], s->poc[1]);
	return s->present[1] ? s->poc[1] : s->poc[0];
}

/* FrameNumWrap (8.2.4.1) of a stored frame relative to the current picture */
static int fnw(const struct avc_dpb *d, const struct avc_dpb_store *s)
{
	int f = (int)s->frame_num;

	return f > (int)d->cur_frame_num ? f - (int)d->max_frame_num : f;
}

static void enqueue(struct avc_dpb *d, int i, int poc)
{
	struct avc_dpb_out *o;
	const struct avc_dpb_store *s = &d->st[i];

	d->dbg.enqueue_calls++;
	if (d->outq_count == AVC_DPB_OUTQ) {	/* the caller must drain the queue: report it, never drop silently */
		d->outq_overflow = 1;
		d->dbg.enqueue_overflow++;
		DPBLOG("ENQUEUE OVERFLOW slot=%d poc=%d\n", i, poc);
		return;
	}
	DPBLOG("ENQUEUE slot=%d poc=%d outq=%u->%u\n", i, poc, d->outq_count, d->outq_count + 1);
	o = &d->outq[(d->outq_head + d->outq_count) % AVC_DPB_OUTQ];
	o->slot = i;
	o->poc = poc;
	o->user = s->user;
	o->coding = s->coding;
	o->structure = (s->present[0] && s->present[1]) ? AVC_FRAME : (s->present[1] ? AVC_BOTTOM : AVC_TOP);
	o->bff = o->structure == AVC_FRAME && s->poc[1] < s->poc[0];
	d->outq_count++;
}

/* the deferred direct output of a first field (store_picture), now with its second field or known to stay alone */
static void output_deferred(struct avc_dpb *d, int i)
{
	struct avc_dpb_store *s = &d->st[i];

	if (!s->defer_out)
		return;
	s->defer_out = 0;
	enqueue(d, i, frame_poc(s));
	if (!s->in_dpb)
		s->used = 0;
}

static void remove_if_done(struct avc_dpb *d, int i)
{
	struct avc_dpb_store *s = &d->st[i];

	if (s->in_dpb && !s->output && !s->ref[0] && !s->ref[1]) {
		s->in_dpb = 0;
		s->used = 0;
		d->dbg.free_calls++;
		DPBLOG("FREE slot=%d fn=%u poc=%d/%d\n", i, s->frame_num, s->poc[0], s->poc[1]);
	}
}

/* C.4.5.3: output the picture with the smallest POC; 0 if nothing is waiting for output */
static int bump(struct avc_dpb *d)
{
	int best = -1, bp = 0;

	for (unsigned int i = 0; i < d->nslots; i++) {
		const struct avc_dpb_store *s = &d->st[i];

		if (!s->in_dpb || !s->output || (int)i == d->pend)
			continue;	/* (a first field waits for its second field) */
		if (best < 0 || frame_poc(s) < bp) {
			best = (int)i;
			bp = frame_poc(s);
		}
	}
	d->dbg.bump_calls++;
	if (best < 0) {
		d->dbg.bump_fail++;
		DPBLOG("BUMP none (no output-waiting picture)\n");
		return 0;
	}
	d->dbg.bump_ok++;
	DPBLOG("BUMP slot=%d poc=%d\n", best, bp);
	enqueue(d, best, bp);
	d->st[best].output = 0;
	remove_if_done(d, best);
	return 1;
}

static unsigned int count_dpb(const struct avc_dpb *d)
{
	unsigned int n = 0;

	for (unsigned int i = 0; i < d->nslots; i++)
		if (d->st[i].in_dpb)
			n++;
	return n;
}

/* C.4.5.1 / C.4.5.2: store the picture in slot i. A non-reference frame that would not fit and has the
 * lowest POC of all waiting pictures is output directly (C.4.5.2). */
static int store_picture(struct avc_dpb *d, int i, int allow_direct)
{
	struct avc_dpb_store *s = &d->st[i];

	d->dbg.store_calls++;
	DPBLOG("STORE slot=%d allow_direct=%d count=%u/%u poc=%d/%d ref=%d/%d used=%d\n",
	       i, allow_direct, count_dpb(d), d->dpb_size, s->poc[0], s->poc[1], s->ref[0], s->ref[1], s->used);
	for (;;) {
		if (count_dpb(d) < d->dpb_size)
			break;
		if (allow_direct && !s->ref[0] && !s->ref[1] && !s->nonexisting) {
			int lower = 1;

			for (unsigned int k = 0; k < d->nslots; k++)
				if ((int)k != i && d->st[k].in_dpb && d->st[k].output && frame_poc(&d->st[k]) <= frame_poc(s))
					lower = 0;
			if (lower) {
				d->dbg.store_direct++;
				if (allow_direct == 2) {
					/* a first field: the display gets the frame once the second field is in it
					 * (output_deferred); queued now, half of it would be the slot's last picture */
					DPBLOG("STORE DIRECT DEFERRED slot=%d poc=%d (first field)\n", i, frame_poc(s));
					s->defer_out = 1;
					s->output = 0;
					return 0;
				}
				DPBLOG("STORE DIRECT slot=%d poc=%d (non-reference, lowest)\n", i, frame_poc(s));
				enqueue(d, i, frame_poc(s));
				s->output = 0;
				s->used = 0;
				return 0;
			}
		}
		if (!bump(d)) {
			d->dbg.store_fail++;
			DPBLOG("STORE ENOSPC i=%d allow_direct=%d count=%u size=%u refs=%d/%d output=%d nonexist=%d\n",
			       i, allow_direct, count_dpb(d), d->dpb_size, s->ref[0], s->ref[1], s->output, s->nonexisting);
			return -ENOSPC;	/* DPB full of reference pictures: not a conforming stream */
		}
		d->dbg.store_bump++;
	}
	s->in_dpb = 1;
	return 0;
}

/* a slot whose picture waits in the output queue: freed from the DPB, but not shown yet (a frame_num gap fill stores
 * several pictures before the caller drains the queue) */
static int in_outq(const struct avc_dpb *d, unsigned int slot)
{
	for (unsigned int k = 0; k < d->outq_count; k++)
		if (d->outq[(d->outq_head + k) % AVC_DPB_OUTQ].slot == (int)slot)
			return 1;
	return 0;
}

static int alloc_slot(struct avc_dpb *d)
{
	d->dbg.alloc_calls++;
	for (unsigned int i = 0; i < d->nslots; i++)
		if (!d->st[i].used && !(d->held >> i & 1) && !in_outq(d, i)) {
			d->st[i].used = 1;
			d->dbg.alloc_ok++;
			DPBLOG("ALLOC slot=%u (used=%u/%u)\n", i, count_dpb(d), d->nslots);
			return (int)i;
		}
	d->dbg.alloc_fail++;
	DPBLOG("ALLOC FAILED (all %u slots used)\n", d->nslots);
	return -1;
}

/* ---- reference marking (8.2.5) ---- */

static int numbers_for(const struct avc_dpb *d, const struct avc_dpb_store *s, int f, int *pic_num, int *lt_num)
{
	int field = d->cur_structure != AVC_FRAME;
	int same = field && f == d->cur_structure;

	if (pic_num)
		*pic_num = field ? 2 * fnw(d, s) + same : fnw(d, s);
	if (lt_num)
		*lt_num = field ? 2 * s->lt_idx + same : s->lt_idx;
	return 0;
}

/* finds a short-term (kind SHORT) or long-term (kind LONG) picture with the given PicNum / LongTermPicNum */
static int find_pic(struct avc_dpb *d, int kind, int num, int *si, int *sf)
{
	for (unsigned int i = 0; i < d->nslots; i++) {
		struct avc_dpb_store *s = &d->st[i];
		int n;

		if (!s->in_dpb)
			continue;
		if (d->cur_structure == AVC_FRAME) {
			if (s->ref[0] != kind || s->ref[1] != kind)
				continue;
			numbers_for(d, s, AVC_FRAME, kind == SHORT ? &n : NULL, kind == LONG ? &n : NULL);
			if (n == num) {
				*si = (int)i;
				*sf = AVC_FRAME;
				return 1;
			}
		} else {
			for (int f = 0; f < 2; f++) {
				if (s->ref[f] != kind)
					continue;
				numbers_for(d, s, f, kind == SHORT ? &n : NULL, kind == LONG ? &n : NULL);
				if (n == num) {
					*si = (int)i;
					*sf = f;
					return 1;
				}
			}
		}
	}
	return 0;
}

static void unmark(struct avc_dpb_store *s, int f)
{
	if (f == AVC_FRAME) {
		s->ref[0] = s->ref[1] = UNUSED;
	} else {
		s->ref[f] = UNUSED;
	}
}

static void set_mark(struct avc_dpb_store *s, int f, int kind)
{
	if (f == AVC_FRAME) {
		s->ref[0] = s->ref[1] = kind;
	} else {
		s->ref[f] = kind;
	}
}

/* 8.2.5.3 sliding window; 'cur' is the store being marked (not counted) */
static void sliding_window(struct avc_dpb *d, int cur)
{
	d->dbg.slide_calls++;
	DPBLOG("SLIDE cur=%d max_ref=%u\n", cur, d->sps.max_num_ref_frames);
	for (;;) {
		int nref = 0, victim = -1, vfn = 0;

		for (unsigned int i = 0; i < d->nslots; i++) {
			const struct avc_dpb_store *s = &d->st[i];

			if ((int)i == cur || !s->in_dpb || (!s->ref[0] && !s->ref[1]))
				continue;
			nref++;
			if (s->ref[0] == SHORT || s->ref[1] == SHORT) {
				if (victim < 0 || fnw(d, s) < vfn) {
					victim = (int)i;
					vfn = fnw(d, s);
				}
			}
		}
		if (nref < (int)(d->sps.max_num_ref_frames ? d->sps.max_num_ref_frames : 1) || victim < 0)
			return;
		d->dbg.slide_unmarks++;
		DPBLOG("SLIDE unmark victim=%d fn=%u\n", victim, d->st[victim].frame_num);
		for (int f = 0; f < 2; f++)
			if (d->st[victim].ref[f] == SHORT)
				d->st[victim].ref[f] = UNUSED;
		remove_if_done(d, victim);
	}
}

/* mmco 3 / 6: a long-term index is given to a field or frame; other pictures that hold it lose it */
static void free_lt_idx(struct avc_dpb *d, int idx, int keep)
{
	for (unsigned int i = 0; i < d->nslots; i++) {
		struct avc_dpb_store *s = &d->st[i];

		if ((int)i == keep || !s->in_dpb)
			continue;
		if ((s->ref[0] == LONG || s->ref[1] == LONG) && s->lt_idx == idx) {
			for (int f = 0; f < 2; f++)
				if (s->ref[f] == LONG)
					s->ref[f] = UNUSED;
			remove_if_done(d, (int)i);
		}
	}
}

/* MMCO 3 / 6: long_term_frame_idx may not exceed MaxLongTermFrameIdx (7.4.3.3); such an operation is ignored and
   counted (a damaged header, or the MMCO 4 that set the limit was lost) */
static int lt_idx_ok(struct avc_dpb *d, const struct avc_dpb_mmco *m)
{
	if ((int)m->long_term_frame_idx <= d->max_lt_idx && m->long_term_frame_idx < AVC_DPB_MAX_SLOTS)
		return 1;
	d->dbg.mmco_bad++;
	DPBLOG("MMCO %u long_term_frame_idx %u over max %d: ignored\n", m->op, m->long_term_frame_idx, d->max_lt_idx);
	return 0;
}

static int apply_mmco(struct avc_dpb *d, const struct avc_dpb_slice *sh, int cur, int *mmco5)
{
	int curpic = d->cur_structure == AVC_FRAME ? AVC_FRAME : d->cur_structure;

	for (unsigned int k = 0; k < sh->nmmco; k++) {
		const struct avc_dpb_mmco *m = &sh->mmco[k];
		int pn = 0, si = 0, sf = 0;

		switch (m->op) {
		case 1:
			pn = (int)(d->cur_structure == AVC_FRAME ? d->cur_frame_num : 2 * d->cur_frame_num + 1) - (int)m->diff_minus1 - 1;
			if (!find_pic(d, SHORT, pn, &si, &sf))
				break;		/* not in the DPB: decoding began mid-stream (no IDR), as broadcasts do */
			unmark(&d->st[si], sf);
			remove_if_done(d, si);
			break;
		case 2:
			if (!find_pic(d, LONG, (int)m->long_term_pic_num, &si, &sf))
				break;		/* not in the DPB: decoding began mid-stream (no IDR), as broadcasts do */
			unmark(&d->st[si], sf);
			remove_if_done(d, si);
			break;
		case 3:
			pn = (int)(d->cur_structure == AVC_FRAME ? d->cur_frame_num : 2 * d->cur_frame_num + 1) - (int)m->diff_minus1 - 1;
			if (!lt_idx_ok(d, m))
				break;
			if (!find_pic(d, SHORT, pn, &si, &sf))
				break;		/* not in the DPB: decoding began mid-stream (no IDR), as broadcasts do */
			free_lt_idx(d, (int)m->long_term_frame_idx, si);
			set_mark(&d->st[si], sf, LONG);
			d->st[si].lt_idx = (int)m->long_term_frame_idx;
			break;
		case 4:
			d->max_lt_idx = (int)m->max_long_term_idx_plus1 - 1;
			for (unsigned int i = 0; i < d->nslots; i++) {
				struct avc_dpb_store *s = &d->st[i];

				if (!s->in_dpb)
					continue;
				for (int f = 0; f < 2; f++)
					if (s->ref[f] == LONG && s->lt_idx > d->max_lt_idx)
						s->ref[f] = UNUSED;
				remove_if_done(d, (int)i);
			}
			break;
		case 5:
			for (unsigned int i = 0; i < d->nslots; i++)
				if ((int)i != cur && d->st[i].in_dpb) {
					d->st[i].ref[0] = d->st[i].ref[1] = UNUSED;
					remove_if_done(d, (int)i);
				}
			d->max_lt_idx = -1;
			*mmco5 = 1;
			break;
		case 6:
			if (!lt_idx_ok(d, m))
				break;
			free_lt_idx(d, (int)m->long_term_frame_idx, cur);
			set_mark(&d->st[cur], curpic, LONG);
			d->st[cur].lt_idx = (int)m->long_term_frame_idx;
			break;
		default:
			return -EINVAL;
		}
	}
	return 0;
}

/* ---- POC (8.2.1) ---- */

static int poc_frame_num_offset(const struct avc_dpb *d, int idr, unsigned int frame_num)
{
	if (idr)
		return 0;
	if (d->prev_frame_num > frame_num)
		return d->prev_frame_num_offset + (int)d->max_frame_num;
	return d->prev_frame_num_offset;
}

static int compute_poc(struct avc_dpb *d, const struct avc_dpb_slice *sh, int *top, int *bot, int *msb, int *fno)
{
	int field = sh->field_pic, bottom = sh->bottom_field;

	*msb = 0;
	*fno = 0;
	if (d->sps.poc_type == 0) {
		int pmsb, plsb, lsb = (int)sh->poc_lsb, half = (int)d->max_poc_lsb / 2;

		if (sh->idr) {
			pmsb = plsb = 0;
		} else if (d->prev_mmco5) {
			pmsb = 0;
			plsb = d->prev_ref_bottom_field ? 0 : d->prev_ref_top_poc;
		} else {
			pmsb = d->prev_poc_msb;
			plsb = d->prev_poc_lsb;
		}
		if (lsb < plsb && plsb - lsb >= half)
			*msb = pmsb + (int)d->max_poc_lsb;
		else if (lsb > plsb && lsb - plsb > half)
			*msb = pmsb - (int)d->max_poc_lsb;
		else
			*msb = pmsb;
		if (!field) {
			*top = *msb + lsb;
			*bot = *top + sh->delta_poc_bottom;
		} else if (!bottom) {
			*top = *msb + lsb;
		} else {
			*bot = *msb + lsb;
		}
		return 0;
	}

	*fno = poc_frame_num_offset(d, sh->idr, sh->frame_num);
	if (d->sps.poc_type == 2) {
		int temp;

		if (sh->idr)
			temp = 0;
		else if (!sh->nal_ref_idc)
			temp = 2 * (*fno + (int)sh->frame_num) - 1;
		else
			temp = 2 * (*fno + (int)sh->frame_num);
		if (!field)
			*top = *bot = temp;
		else if (!bottom)
			*top = temp;
		else
			*bot = temp;
		return 0;
	}

	/* poc_type 1 */
	{
		unsigned int n = d->sps.num_ref_frames_in_poc_cycle;
		int abs_fn = 0, expected = 0, delta_cycle = 0;

		for (unsigned int i = 0; i < n; i++)
			delta_cycle += d->sps.offset_for_ref_frame[i];
		if (n)
			abs_fn = *fno + (int)sh->frame_num;
		if (!sh->nal_ref_idc && abs_fn > 0)
			abs_fn--;
		if (abs_fn > 0) {
			int cyc = (abs_fn - 1) / (int)n, in_cyc = (abs_fn - 1) % (int)n;

			expected = cyc * delta_cycle;
			for (int i = 0; i <= in_cyc; i++)
				expected += d->sps.offset_for_ref_frame[i];
		}
		if (!sh->nal_ref_idc)
			expected += d->sps.offset_for_non_ref_pic;
		if (!field) {
			*top = expected + sh->delta_poc[0];
			*bot = *top + d->sps.offset_for_top_to_bottom_field + sh->delta_poc[1];
		} else if (!bottom) {
			*top = expected + sh->delta_poc[0];
		} else {
			*bot = expected + d->sps.offset_for_top_to_bottom_field + sh->delta_poc[0];
		}
	}
	return 0;
}

/* ---- picture start / end ---- */

/* 8.2.5.2: non-existing frames for missing frame_num values */
static int fill_frame_num_gap(struct avc_dpb *d, unsigned int frame_num)
{
	unsigned int fn = (d->prev_ref_frame_num + 1) % d->max_frame_num;
	unsigned int gap = (frame_num + d->max_frame_num - fn) % d->max_frame_num;
	unsigned int keep = d->sps.max_num_ref_frames ? d->sps.max_num_ref_frames : 1;

	/* the sliding window keeps only the last max_num_ref_frames of them: the earlier ones would be stored and
	   pushed out again (a corrupt frame_num in a damaged stream could ask for up to 65535) */
	if (gap > keep)
		fn = (frame_num + d->max_frame_num - keep) % d->max_frame_num;
	while (fn != frame_num) {
		int s;

		d->cur_frame_num = fn;
		d->cur_structure = AVC_FRAME;
		sliding_window(d, -1);
		s = alloc_slot(d);
		if (s < 0)
			return -ENOSPC;
		memset(&d->st[s], 0, sizeof(d->st[s]));
		d->st[s].used = 1;
		d->st[s].ref[0] = d->st[s].ref[1] = SHORT;
		d->st[s].present[0] = d->st[s].present[1] = 1;
		d->st[s].frame_num = fn;
		d->st[s].nonexisting = 1;
		d->st[s].coding = AVC_CODING_FRAME;
		if (store_picture(d, s, 0))
			return -ENOSPC;
		if (d->sps.poc_type != 0) {
			d->prev_frame_num_offset = poc_frame_num_offset(d, 0, fn);
		}
		d->prev_frame_num = fn;
		d->prev_ref_frame_num = fn;
		d->prev_mmco5 = 0;
		fn = (fn + 1) % d->max_frame_num;
	}
	return 0;
}

int avc_dpb_begin(struct avc_dpb *d, const struct avc_dpb_slice *sh, unsigned long user, struct avc_dpb_pic *pic)
{
	int top = 0, bot = 0, msb, fno, s, second = 0, structure;
	struct avc_dpb_store *st;

	if (d->cur != -1)
		return -EINVAL;	/* previous picture not ended */
	if (d->outq_overflow)
		return -ENOSPC;
	if (sh->frame_num >= d->max_frame_num)
		return -EINVAL;
	structure = sh->field_pic ? (sh->bottom_field ? AVC_BOTTOM : AVC_TOP) : AVC_FRAME;

	if (!d->started) {
		d->prev_ref_frame_num = sh->idr ? 0 : sh->frame_num;
		d->prev_frame_num = sh->frame_num;
		d->started = 1;
	} else if (!sh->idr && sh->frame_num != d->prev_ref_frame_num &&
		   sh->frame_num != (d->prev_ref_frame_num + 1) % d->max_frame_num) {
		if (!d->sps.gaps_in_frame_num_allowed && !d->conceal)
			return -EPROTO;	/* unintentional loss of pictures */
		if (fill_frame_num_gap(d, sh->frame_num))
			return -ENOSPC;
	}

	/* second field of a complementary field pair (7.4.1.2.4, 3.30, 3.31): opposite parity, same frame_num,
	 * same reference-ness, the immediately preceding picture was its first field, and it is not an IDR */
	if (structure != AVC_FRAME && d->pend >= 0 && !sh->idr && (int)sh->bottom_field != d->pend_bottom &&
	    sh->frame_num == d->pend_frame_num && (sh->nal_ref_idc != 0) == (d->pend_ref != 0)) {
		second = 1;
		s = d->pend;
	} else {
		if (d->pend >= 0)
			output_deferred(d, d->pend);	/* an unpaired field: shown alone */
		d->pend = -1;
		s = alloc_slot(d);
		if (s < 0)
			return -ENOSPC;
	}

	d->cur_frame_num = sh->frame_num;
	d->cur_structure = structure;
	d->cur_idr = sh->idr;
	d->cur_ref = sh->nal_ref_idc != 0;
	d->cur_second = second;
	DPBLOG("BEGIN pic=%lu fn=%u struct=%d second=%d ref=%u idr=%d slot=%d in_dpb=%u/%u\n",
	       user, sh->frame_num, structure, second, sh->nal_ref_idc, sh->idr, s, count_dpb(d), d->dpb_size);
	if (compute_poc(d, sh, &top, &bot, &msb, &fno))
		return -EINVAL;
	d->cur_poc_msb = msb;
	d->cur_frame_num_offset = fno;
	d->cur_top_poc = top;
	d->cur_bottom_poc = bot;

	st = &d->st[s];
	if (!second) {
		memset(st, 0, sizeof(*st));
		st->used = 1;
		st->frame_num = sh->frame_num;
		st->coding = AVC_CODING_FRAME;
		st->user = user;
		st->idr = sh->idr;
	}
	if (structure == AVC_FRAME) {
		st->present[0] = st->present[1] = 1;
		st->poc[0] = top;
		st->poc[1] = bot;
		st->coding = d->sps.mb_adaptive_frame_field ? AVC_CODING_MBAFF : AVC_CODING_FRAME;
		if (!d->sps.frame_mbs_only && !d->sps.mb_adaptive_frame_field)
			st->coding = AVC_CODING_FRAME;
	} else {
		st->present[structure] = 1;
		st->poc[structure] = structure == AVC_TOP ? top : bot;
		st->coding = AVC_CODING_PAIR;
	}
	d->cur = s;

	pic->slot = s;
	pic->structure = structure;
	pic->second_field = second;
	pic->top_poc = top;
	pic->bottom_poc = bot;
	pic->frame_num = sh->frame_num;
	pic->coding = st->coding;
	pic->poc = structure == AVC_FRAME ? (top < bot ? top : bot) : (structure == AVC_TOP ? top : bot);
	return 0;
}

/* ---- reference picture lists (8.2.4) ---- */

/* 8.2.4.2.5: fields of the frame list alternate in parity, starting with the current parity */
/* ---- reference picture lists (8.2.4) ---- */

/* 8.2.4.2.5: the fields of an ordered frame list alternate in parity, starting with the current parity;
 * when one parity runs out, the rest of the other parity follows in order. */
static unsigned int alternate(const struct avc_dpb *d, const int *list, unsigned int n, int kind, int parity,
			      struct cand *out)
{
	struct cand same[AVC_DPB_MAX_SLOTS], opp[AVC_DPB_MAX_SLOTS];
	unsigned int ns = 0, no = 0, k = 0, i = 0, j = 0;

	for (unsigned int x = 0; x < n; x++) {
		const struct avc_dpb_store *s = &d->st[list[x]];

		if (s->ref[parity] == kind)
			same[ns++] = (struct cand){ list[x], parity, kind == LONG };
		if (s->ref[!parity] == kind)
			opp[no++] = (struct cand){ list[x], !parity, kind == LONG };
	}
	while (i < ns || j < no) {
		if (i < ns)
			out[k++] = same[i++];
		if (j < no)
			out[k++] = opp[j++];
	}
	return k;
}

/* PicOrderCnt() of a short-term entry in a B list: both fields used for reference -> min, else the one used */
static int entry_poc(const struct avc_dpb_store *s)
{
	if (s->ref[0] == SHORT && s->ref[1] == SHORT)
		return imin(s->poc[0], s->poc[1]);
	return s->ref[0] == SHORT ? s->poc[0] : s->poc[1];
}

/* stores with a 'kind' reference (frames: both fields; fields: any field), sorted by key */
enum key { KEY_FNW, KEY_LT, KEY_POC };

static int store_key(const struct avc_dpb *d, enum key k, const struct avc_dpb_store *s)
{
	switch (k) {
	case KEY_FNW:
		return fnw(d, s);
	case KEY_LT:
		return s->lt_idx;
	default:
		return entry_poc(s);
	}
}

/* idx[0..n) = matching stores, ordered by key (desc if 'desc', else asc); returns n */
static unsigned int gather(const struct avc_dpb *d, int kind, int field_mode, enum key k, int desc,
			   int only_le, int cur, int *idx)
{
	unsigned int n = 0;

	for (unsigned int i = 0; i < d->nslots; i++) {
		const struct avc_dpb_store *s = &d->st[i];
		int key;

		if (!s->in_dpb)
			continue;
		if (field_mode ? !(s->ref[0] == kind || s->ref[1] == kind) : !(s->ref[0] == kind && s->ref[1] == kind))
			continue;
		key = store_key(d, k, s);
		if (only_le == 1 && key > cur)	/* group: key <= cur */
			continue;
		if (only_le == 2 && key <= cur)	/* group: key > cur */
			continue;
		idx[n++] = (int)i;
	}
	for (unsigned int a = 1; a < n; a++)
		for (unsigned int b = a; b > 0; b--) {
			int ka = store_key(d, k, &d->st[idx[b - 1]]), kb = store_key(d, k, &d->st[idx[b]]);

			if (desc ? kb <= ka : kb >= ka)
				break;
			{
				int t = idx[b - 1];

				idx[b - 1] = idx[b];
				idx[b] = t;
			}
		}
	return n;
}

static int cand_poc(const struct avc_dpb_store *s, int f)
{
	return f == AVC_FRAME ? imin(s->poc[0], s->poc[1]) : s->poc[f];
}

/* 8.2.4.3 ref_pic_list_modification on a list of n+1 entries (the last one is a spare) */
static int modify_list(struct avc_dpb *d, const struct avc_dpb_slice *sh, unsigned int X, struct cand *list)
{
	unsigned int n = sh->num_ref_idx_active[X];
	int max_pic = d->cur_structure == AVC_FRAME ? (int)d->max_frame_num : 2 * (int)d->max_frame_num;
	int cur_pic = d->cur_structure == AVC_FRAME ? (int)d->cur_frame_num : 2 * (int)d->cur_frame_num + 1;
	int pred = cur_pic, ref_idx = 0;

	for (unsigned int k = 0; k < sh->nmod[X]; k++) {
		const struct avc_dpb_mod *m = &sh->mod[X][k];
		int si = 0, sf = 0, found;
		int lt = m->idc == 2;
		struct cand pic;

		if (ref_idx > (int)n)
			return -EINVAL;
		if (m->idc == 0 || m->idc == 1) {
			int nowrap, want;

			if (m->idc == 0) {
				nowrap = pred - ((int)m->val + 1);
				if (nowrap < 0)
					nowrap += max_pic;
			} else {
				nowrap = pred + ((int)m->val + 1);
				if (nowrap >= max_pic)
					nowrap -= max_pic;
			}
			pred = nowrap;
			want = nowrap > cur_pic ? nowrap - max_pic : nowrap;
			found = find_pic(d, SHORT, want, &si, &sf);
		} else if (m->idc == 2) {
			found = find_pic(d, LONG, (int)m->val, &si, &sf);
		} else {
			return -EINVAL;
		}
		if (!found) {
			if (d->conceal)
				continue;	/* the picture was lost (live input): the initial list order stays */
			return -EINVAL;
		}
		pic = (struct cand){ si, sf, lt };
		/* 8.2.4.3.1: insert at ref_idx, then drop the later entry for the same picture */
		for (unsigned int c = n; c > (unsigned int)ref_idx; c--)
			list[c] = list[c - 1];
		list[ref_idx++] = pic;
		{
			unsigned int nidx = (unsigned int)ref_idx;

			for (unsigned int c = (unsigned int)ref_idx; c <= n; c++) {
				struct cand e = list[c];

				if (!(e.s == si && e.f == sf && e.lt == lt))
					list[nidx++] = e;
			}
		}
	}
	return 0;
}

int avc_dpb_lists(struct avc_dpb *d, const struct avc_dpb_slice *sh, struct avc_dpb_lists *l)
{
	static struct cand init[2][2 * AVC_DPB_MAX_SLOTS];
	unsigned int cnt[2] = { 0, 0 };
	int idx[2 * AVC_DPB_MAX_SLOTS];
	int field = d->cur_structure != AVC_FRAME, parity = d->cur_structure, cur_poc;
	int nlists = sh->slice_type == 1 ? 2 : (sh->slice_type == 0 || sh->slice_type == 3) ? 1 : 0;

	memset(l, 0, sizeof(*l));
	if (d->cur < 0)
		return -EINVAL;
	if (!nlists)
		return 0;

	if (sh->slice_type != 1) {	/* P, SP: 8.2.4.2.1 (frames), 8.2.4.2.2 + 8.2.4.2.5 (fields) */
		unsigned int n = gather(d, SHORT, field, KEY_FNW, 1, 0, 0, idx);

		if (!field) {
			for (unsigned int k = 0; k < n; k++)
				init[0][cnt[0]++] = (struct cand){ idx[k], AVC_FRAME, 0 };
		} else {
			cnt[0] = alternate(d, idx, n, SHORT, parity, init[0]);
		}
		n = gather(d, LONG, field, KEY_LT, 0, 0, 0, idx);
		if (!field) {
			for (unsigned int k = 0; k < n; k++)
				init[0][cnt[0]++] = (struct cand){ idx[k], AVC_FRAME, 1 };
		} else {
			unsigned int m = alternate(d, idx, n, LONG, parity, init[0] + cnt[0]);

			cnt[0] += m;
		}
	} else {			/* B: 8.2.4.2.3 (frames), 8.2.4.2.4 + 8.2.4.2.5 (fields) */
		unsigned int n0, n1, nl;

		cur_poc = field ? (parity == AVC_TOP ? d->cur_top_poc : d->cur_bottom_poc)
				: imin(d->cur_top_poc, d->cur_bottom_poc);
		/* L0: POC <= cur (desc), then POC > cur (asc); L1: POC > cur (asc), then POC <= cur (desc) */
		n0 = gather(d, SHORT, field, KEY_POC, 1, 1, cur_poc, idx);
		n1 = gather(d, SHORT, field, KEY_POC, 0, 2, cur_poc, idx + n0);
		{
			int lo_n = (int)n0, hi_n = (int)n1;
			int l0[AVC_DPB_MAX_SLOTS], l1[AVC_DPB_MAX_SLOTS];
			unsigned int m0 = 0, m1 = 0;

			for (int k = 0; k < lo_n; k++) l0[m0++] = idx[k];
			for (int k = 0; k < hi_n; k++) l0[m0++] = idx[lo_n + k];
			for (int k = 0; k < hi_n; k++) l1[m1++] = idx[lo_n + k];
			for (int k = 0; k < lo_n; k++) l1[m1++] = idx[k];
			if (!field) {
				for (unsigned int k = 0; k < m0; k++) init[0][cnt[0]++] = (struct cand){ l0[k], AVC_FRAME, 0 };
				for (unsigned int k = 0; k < m1; k++) init[1][cnt[1]++] = (struct cand){ l1[k], AVC_FRAME, 0 };
			} else {
				cnt[0] = alternate(d, l0, m0, SHORT, parity, init[0]);
				cnt[1] = alternate(d, l1, m1, SHORT, parity, init[1]);
			}
		}
		nl = gather(d, LONG, field, KEY_LT, 0, 0, 0, idx);
		if (!field) {
			for (unsigned int k = 0; k < nl; k++) {
				init[0][cnt[0]++] = (struct cand){ idx[k], AVC_FRAME, 1 };
				init[1][cnt[1]++] = (struct cand){ idx[k], AVC_FRAME, 1 };
			}
		} else {
			unsigned int m = alternate(d, idx, nl, LONG, parity, init[0] + cnt[0]);

			cnt[0] += m;
			m = alternate(d, idx, nl, LONG, parity, init[1] + cnt[1]);
			cnt[1] += m;
		}
		/* 8.2.4.2.3: RefPicList1 equal to RefPicList0 with more than one entry: swap its first two entries */
		if (cnt[1] > 1 && cnt[0] == cnt[1]) {
			unsigned int same = 1;

			for (unsigned int k = 0; k < cnt[0]; k++)
				if (init[0][k].s != init[1][k].s || init[0][k].f != init[1][k].f || init[0][k].lt != init[1][k].lt)
					same = 0;
			if (same) {
				struct cand t = init[1][0];

				init[1][0] = init[1][1];
				init[1][1] = t;
			}
		}
	}

	for (int X = 0; X < nlists; X++) {
		unsigned int n = sh->num_ref_idx_active[X];
		struct cand list[AVC_DPB_MAX_REFS + 1];

		if (n < 1 || n > AVC_DPB_MAX_REFS - 1)
			return -EINVAL;
		/* 8.2.4.2: the initial list is truncated to num_ref_idx_active; entries past its end are "no reference" */
		for (unsigned int k = 0; k <= n; k++)
			list[k] = (struct cand){ -1, 0, 0 };
		for (unsigned int k = 0; k < cnt[X] && k < n; k++)
			list[k] = init[X][k];
		if (sh->nmod[X] && modify_list(d, sh, X, list))
			return -EINVAL;
		l->n[X] = n;
		for (unsigned int k = 0; k < n; k++) {
			struct avc_dpb_ref *r = &l->ref[X][k];

			if (list[k].s < 0) {
				r->slot = -1;
				r->parity = -1;
				continue;
			}
			r->slot = list[k].s;
			r->parity = list[k].f;
			r->long_term = list[k].lt;
			r->poc = cand_poc(&d->st[list[k].s], list[k].f);
			r->user = d->st[list[k].s].user;
		}
	}
	return 0;
}

/* ---- end of picture (8.2.5, C.4.4, C.4.5) ---- */

/* the mark of the current picture: its frame (both fields) or its field */
static int cur_mark(const struct avc_dpb_store *st, int structure)
{
	return structure == AVC_FRAME ? st->ref[0] : st->ref[structure];
}

int avc_dpb_end(struct avc_dpb *d, const struct avc_dpb_slice *sh)
{
	int s = d->cur, mmco5 = 0, structure = d->cur_structure;
	struct avc_dpb_store *st;

	if (s < 0)
		return -EINVAL;
	DPBLOG("END pic=%lu fn=%u struct=%d second=%d ref=%d outq=%u adaptive=%d nmmco=%u\n",
	       d->st[s].user, d->cur_frame_num, structure, d->cur_second, d->cur_ref, d->outq_count,
	       sh->adaptive_marking, sh->nmmco);
	st = &d->st[s];

	/* 8.2.5.1 marking of the current picture */
	if (d->cur_ref) {
		if (d->cur_idr) {
			for (unsigned int i = 0; i < d->nslots; i++)
				if ((int)i != s && d->st[i].in_dpb)
					d->st[i].ref[0] = d->st[i].ref[1] = UNUSED;
			if (sh->long_term_reference_flag) {
				set_mark(st, structure, LONG);
				st->lt_idx = 0;
				d->max_lt_idx = 0;
			} else {
				set_mark(st, structure, SHORT);
				d->max_lt_idx = -1;
			}
		} else {
			if (sh->adaptive_marking) {
				int r = apply_mmco(d, sh, s, &mmco5);

				if (r)
					return r;
			} else {
				/* 8.2.5.3: no sliding window for the second field of a reference frame */
				int pair_short = d->cur_second && structure != AVC_FRAME && st->ref[!structure] == SHORT;

				if (!pair_short)
					sliding_window(d, s);
			}
			if (cur_mark(st, structure) != LONG)	/* mmco 6 may have made it long-term */
				set_mark(st, structure, SHORT);
		}
	}

	/* C.4.4: IDR and mmco 5 empty the DPB before the picture is stored (no_output_of_prior_pics: discard) */
	if (d->cur_idr || mmco5) {
		if (!(d->cur_idr && sh->no_output_of_prior_pics))
			while (bump(d))
				;
		for (unsigned int i = 0; i < d->nslots; i++)
			if ((int)i != s && d->st[i].in_dpb) {
				d->st[i].ref[0] = d->st[i].ref[1] = UNUSED;
				d->st[i].output = 0;
				d->st[i].in_dpb = 0;
				d->st[i].used = 0;
			}
	}

	if (mmco5) {
		/* 8.2.1: after mmco 5 the POCs of the picture are relative to it, its frame_num is 0 */
		if (structure == AVC_FRAME) {
			int temp = imin(d->cur_top_poc, d->cur_bottom_poc);

			d->cur_top_poc -= temp;
			d->cur_bottom_poc -= temp;
			st->poc[0] = d->cur_top_poc;
			st->poc[1] = d->cur_bottom_poc;
		} else if (structure == AVC_TOP) {
			d->cur_top_poc = st->poc[0] = 0;
		} else {
			d->cur_bottom_poc = st->poc[1] = 0;
		}
		st->frame_num = 0;
	}

	/* POC and frame_num state for the next picture */
	if (d->cur_ref) {
		d->prev_ref_frame_num = mmco5 ? 0 : d->cur_frame_num;
		if (d->sps.poc_type == 0) {
			if (mmco5) {
				d->prev_mmco5 = 1;
				d->prev_ref_bottom_field = structure == AVC_BOTTOM;
				d->prev_ref_top_poc = d->cur_top_poc;
				d->prev_poc_msb = 0;
				d->prev_poc_lsb = 0;
			} else {
				d->prev_mmco5 = 0;
				d->prev_poc_msb = d->cur_poc_msb;
				d->prev_poc_lsb = (int)sh->poc_lsb;
			}
		}
	}
	d->prev_frame_num_offset = mmco5 ? 0 : d->cur_frame_num_offset;
	d->prev_frame_num = mmco5 ? 0 : d->cur_frame_num;

	/* storage (C.4.5): the second field is already in the DPB with its first field */
	if (d->cur_second) {
		d->pend = -1;
		output_deferred(d, s);
	} else if (structure == AVC_FRAME) {
		d->pend = -1;
		st->output = !st->nonexisting;
		if (store_picture(d, s, 1))
			return -ENOSPC;
		if (!st->in_dpb)
			st->used = 0;	/* output directly (C.4.5.2) */
	} else {
		st->output = 1;
		/* C.4.5.2: a non-reference field may be output directly when the DPB is full of references
		 * that are no longer waiting for output (the same rule as for a non-reference frame). */
		if (store_picture(d, s, d->cur_ref ? 0 : 2))
			return -ENOSPC;
		d->pend = s;
		d->pend_frame_num = d->cur_frame_num;
		d->pend_ref = d->cur_ref;
		d->pend_bottom = structure == AVC_BOTTOM;
	}
	d->cur = -1;
	DPBLOG("END DONE slot=%d in_dpb=%u/%u outq=%u overflow=%d\n",
	       s, count_dpb(d), d->dpb_size, d->outq_count, d->outq_overflow);
	return d->outq_overflow ? -ENOSPC : 0;
}

int avc_dpb_output(struct avc_dpb *d, struct avc_dpb_out *o)
{
	if (!d->outq_count)
		return 0;
	*o = d->outq[d->outq_head];
	d->outq_head = (d->outq_head + 1) % AVC_DPB_OUTQ;
	d->outq_count--;
	d->dbg.output_pops++;
	DPBLOG("POP slot=%d poc=%d outq=%u\n", o->slot, o->poc, d->outq_count);
	return 1;
}

void avc_dpb_flush(struct avc_dpb *d)
{
	if (d->pend >= 0)
		output_deferred(d, d->pend);
	d->pend = -1;
	while (bump(d))
		;
}

uint32_t avc_dpb_rec40(const struct avc_dpb_lists *l, unsigned int idx)
{
	uint32_t v = 0x80000000U | (idx & 0xFF) << 16;

	if (idx < l->n[0] && l->ref[0][idx].slot >= 0)
		v |= (uint32_t)(l->ref[0][idx].slot & 0x7F) << 1 | (l->ref[0][idx].parity == AVC_BOTTOM);
	if (idx < l->n[1] && l->ref[1][idx].slot >= 0)
		v |= (uint32_t)(l->ref[1][idx].slot & 0x7F) << 9 | (l->ref[1][idx].parity == AVC_BOTTOM) << 8;
	return v;
}

int avc_dpb_can_begin(const struct avc_dpb *d)
{
	for (unsigned int i = 0; i < d->nslots; i++)
		if (!d->st[i].used && !(d->held >> i & 1) && !in_outq(d, i))
			return 1;
	/* none free: a second field reuses its first field's slot; otherwise only the display can give one back */
	return d->pend >= 0 || !d->held;
}
