/* H.264 decoded picture buffer: POC, frame_num gaps, reference marking (sliding window, MMCO 1-6),
 * reference picture lists (8.2.4, frames and fields, modification, long-term) and output order (C.4.5).
 *
 * Pure C, no hardware access: the caller parses the slice headers, calls the functions below and gets
 * back slot indices (frame stores) and list entries. Slots are the frame stores; both fields of a frame
 * share one slot. The caller owns the slot memory.
 *
 * Usage per picture (a frame or a field):
 *   avc_dpb_begin()          first slice of the picture: POC, slot, frame_num gap handling
 *   avc_dpb_lists()          every slice of a P/B picture: RefPicList0/1 (after the modification process)
 *   avc_dpb_end()            after the last slice: marking, storage, output bumping
 * avc_dpb_output() pops pictures in output order; avc_dpb_flush() at end of stream.
 *
 * Slot count: nslots >= dpb_size + 1 (the +1 is the picture being decoded), see avc_dpb_init().
 */
#ifndef AVC_DPB_H
#define AVC_DPB_H

#include <stdint.h>

#define AVC_DPB_MAX_SLOTS	17	/* 16 frame buffers + the picture being decoded */
#define AVC_DPB_MAX_REFS	33	/* num_ref_idx_lX_active_minus1 + 1 <= 32, +1 spare for the modification process */
#define AVC_DPB_MAX_MODS	(AVC_DPB_MAX_REFS + 1)
#define AVC_DPB_MAX_MMCO	66
#define AVC_DPB_OUTQ		64

/* structure of a picture / list entry */
#define AVC_TOP		0
#define AVC_BOTTOM	1
#define AVC_FRAME	2

/* coding of the decoded frame, as the engine's item2 field (A54 notes): 0 frame, 1 field pair, 2 MBAFF frame */
#define AVC_CODING_FRAME	0
#define AVC_CODING_PAIR		1
#define AVC_CODING_MBAFF	2

/* Diagnostics: every slot allocation / release, every bump / direct output, with totals. */
struct avc_dpb_stats {
	unsigned long alloc_calls, alloc_ok, alloc_fail;
	unsigned long free_calls;	/* remove_if_done() actually released a store */
	unsigned long store_calls, store_direct, store_bump, store_fail;
	unsigned long bump_calls, bump_ok, bump_fail;
	unsigned long enqueue_calls, enqueue_overflow;
	unsigned long slide_calls, slide_unmarks;
	unsigned long mark_calls;
	unsigned long output_pops;
	unsigned long mmco_bad;		/* MMCO 3 / 6 with a long_term_frame_idx over MaxLongTermFrameIdx: ignored */
};

struct avc_dpb_sps {
	unsigned int log2_max_frame_num;	/* 4..16 */
	unsigned int poc_type;			/* 0, 1, 2 */
	unsigned int log2_max_poc_lsb;		/* poc_type 0: 4..16 */
	int delta_pic_order_always_zero;	/* poc_type 1 */
	int offset_for_non_ref_pic;
	int offset_for_top_to_bottom_field;
	unsigned int num_ref_frames_in_poc_cycle;	/* <= 255 */
	int offset_for_ref_frame[256];
	unsigned int max_num_ref_frames;
	int gaps_in_frame_num_allowed;
	unsigned int frame_mbs_only;
	unsigned int mb_adaptive_frame_field;	/* SPS flag, meaningful when frame_mbs_only == 0 */
	unsigned int pic_width_mbs;
	unsigned int pic_height_map_units;	/* pic_height_in_map_units (MB pairs when frame_mbs_only == 0) */
	unsigned int level_idc;			/* for MaxDpbMbs (A.3.1, Table A-1) */
	unsigned int max_dec_frame_buffering;	/* VUI bitstream_restriction value, 0 = not present (use level) */
};

struct avc_dpb_mod {			/* ref_pic_list_modification entry */
	unsigned int idc;		/* 0, 1: abs_diff_pic_num_minus1 in val; 2: long_term_pic_num in val */
	unsigned int val;
};

struct avc_dpb_mmco {			/* dec_ref_pic_marking entry */
	unsigned int op;		/* 1..6 */
	unsigned int diff_minus1;	/* op 1, 3 */
	unsigned int long_term_pic_num;	/* op 2 */
	unsigned int long_term_frame_idx;	/* op 3, 6 */
	unsigned int max_long_term_idx_plus1;	/* op 4 */
};

/* One slice header, after parsing. num_ref_idx_active is the final value (override or PPS default), minus1 + 1. */
struct avc_dpb_slice {
	unsigned int first_mb;
	unsigned int slice_type;	/* 0 P, 1 B, 2 I, 3 SP, 4 SI (already % 5) */
	unsigned int frame_num;
	int field_pic;
	int bottom_field;
	int idr;			/* nal_unit_type == 5 */
	unsigned int nal_ref_idc;
	unsigned int idr_pic_id;
	unsigned int poc_lsb;		/* poc_type 0 */
	int delta_poc_bottom;		/* poc_type 0, frame */
	int delta_poc[2];		/* poc_type 1 */
	int direct_spatial;
	unsigned int num_ref_idx_active[2];
	unsigned int nmod[2];
	struct avc_dpb_mod mod[2][AVC_DPB_MAX_MODS];
	int adaptive_marking;
	unsigned int nmmco;
	struct avc_dpb_mmco mmco[AVC_DPB_MAX_MMCO];
	int no_output_of_prior_pics;
	int long_term_reference_flag;
};

/* One list entry. slot < 0: "no reference picture". */
struct avc_dpb_ref {
	int slot;
	int parity;			/* AVC_TOP, AVC_BOTTOM, AVC_FRAME */
	int long_term;
	int poc;			/* POC of the referenced frame (both fields) or field */
	unsigned long user;		/* caller id given to avc_dpb_begin() of that picture */
};

struct avc_dpb_lists {
	unsigned int n[2];
	struct avc_dpb_ref ref[2][AVC_DPB_MAX_REFS];
};

struct avc_dpb_pic {			/* result of avc_dpb_begin() */
	int slot;
	int structure;			/* AVC_TOP, AVC_BOTTOM, AVC_FRAME */
	int second_field;		/* 1: this field completes the frame in 'slot' */
	int top_poc, bottom_poc;	/* POC of this picture (the field only, for a field) */
	int poc;			/* PicOrderCnt() of this picture */
	unsigned int frame_num;
	int coding;			/* AVC_CODING_* */
};

struct avc_dpb_out {			/* one picture leaving the DPB */
	int slot;
	int poc;
	unsigned long user;
	int coding;
	int structure;
	int bff;			/* a frame (both fields): the bottom field comes first (its POC is lower) */
};

struct avc_dpb {
	struct avc_dpb_sps sps;
	unsigned int nslots;
	unsigned int dpb_size;		/* frame buffers in the DPB (C.4.5.3), excluding the current picture */
	unsigned int max_frame_num;
	unsigned int max_poc_lsb;
	int max_lt_idx;			/* MaxLongTermFrameIdx, -1 = no long-term frame indices */

	struct avc_dpb_store {
		int used;		/* holds a frame or field of a picture */
		int in_dpb;		/* counted in the DPB (stored) */
		int ref[2];		/* per field: 0 unused, 1 short-term, 2 long-term */
		int present[2];		/* field decoded */
		int poc[2];
		unsigned int frame_num;
		int lt_idx;
		int output;		/* waiting for output */
		int nonexisting;
		int coding;
		unsigned long user;
		int idr;
		int defer_out;		/* a first field to output directly (C.4.5.2): with its second field */
	} st[AVC_DPB_MAX_SLOTS];

	/* POC state (8.2.1) */
	int prev_poc_msb, prev_poc_lsb;
	int prev_frame_num_offset;
	unsigned int prev_frame_num;
	unsigned int prev_ref_frame_num;
	int prev_mmco5;			/* previous picture had memory_management_control_operation 5 */
	int prev_ref_bottom_field;	/* type 0: after mmco5 the lsb comes from the previous reference picture */
	int prev_ref_top_poc;
	int started;

	/* current picture */
	int cur;			/* slot being decoded or -1 */
	unsigned int cur_frame_num;
	int cur_structure;
	int cur_second;
	int cur_idr;
	int cur_ref;
	int cur_poc_msb;
	int cur_frame_num_offset;
	int cur_top_poc, cur_bottom_poc;
	int pend;			/* slot of an unpaired first field waiting for its second field, -1 none */
	unsigned int pend_frame_num;
	int pend_ref;
	int pend_bottom;		/* parity of the unpaired first field */

	struct avc_dpb_out outq[AVC_DPB_OUTQ];
	unsigned int outq_head, outq_count;
	int outq_overflow;		/* set when the output queue was full: the caller did not drain it (-ENOSPC) */

	struct avc_dpb_stats dbg;	/* diagnostics: allocations, releases, bumps, outputs */
	unsigned int held;		/* slots the caller cannot write yet (on screen / queued for display) */
	int conceal;			/* live input: a frame_num gap is filled (8.2.5.2) even when the SPS does not
					 * allow gaps; the lost pictures become "non-existing" references */
};

/* a picture can start: a slot is free (not used, not held), or a first field waits for its second field */
int avc_dpb_can_begin(const struct avc_dpb *d);

/* MaxDpbMbs (Table A-1) / frame size in MBs, capped at 16; 0 if the level is unknown. */
unsigned int avc_dpb_size_from_level(unsigned int level_idc, unsigned int frame_mbs);

/* Returns 0 or a negative errno. nslots must be >= dpb_size + 1 (dpb_size is returned in d->dpb_size). */
int avc_dpb_init(struct avc_dpb *d, const struct avc_dpb_sps *sps, unsigned int nslots);

/* First slice of a picture. 'user' is stored with the picture and returned by the output and list functions. */
int avc_dpb_begin(struct avc_dpb *d, const struct avc_dpb_slice *sh, unsigned long user, struct avc_dpb_pic *pic);

/* Reference picture lists of one slice of the current picture (8.2.4). */
int avc_dpb_lists(struct avc_dpb *d, const struct avc_dpb_slice *sh, struct avc_dpb_lists *l);

/* After the last slice of the picture (sh = its first slice, carries the marking). */
int avc_dpb_end(struct avc_dpb *d, const struct avc_dpb_slice *sh);

/* One +0x40 record (list index idx) in the engine's format, see docs/research/avc_a54_interlace.md (3):
 * 0x80000000 | idx<<16 | L0slot<<1 | L0bottom | L1slot<<9 | L1bottom<<8. An index past the end of a list
 * is written as zeros (slot 0, top), which is what the firmware writes (S_paff2r, o_1080 traces). */
uint32_t avc_dpb_rec40(const struct avc_dpb_lists *l, unsigned int idx);

/* Pops the next picture in output order; returns 1 with *o filled, 0 if none. */
int avc_dpb_output(struct avc_dpb *d, struct avc_dpb_out *o);

/* Snapshot of the diagnostic counters (AVC_DPBDBG=1 enables the per-event trace on stderr). */
void avc_dpb_get_stats(const struct avc_dpb *d, struct avc_dpb_stats *out);

/* End of stream: all waiting pictures are queued for output. */
void avc_dpb_flush(struct avc_dpb *d);

#endif /* AVC_DPB_H */
