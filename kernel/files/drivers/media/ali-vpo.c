/*
 * ALi C3503D main-picture (MP) layer: the video plane of the display engine (VP = 0x18006100), /dev/alivpo.
 *
 * Reference: the vendor firmware of the Ariva A54 (chip 0x10051): open, zoom/scaler, vertical phases,
 * filter block, field interrupt and flip.  The layer reads the decoder's frame slots (ali-video-pool.h) directly:
 * macroblock-tiled 4:2:0, luma and chroma addresses, a line stride in 32-pixel units.
 *
 * Every register change is made inside a "hold" window (VP+0x190 bit 0): the engine takes the shadow values
 * at the next vertical sync only after the hold is released.  The field interrupt (VOU line-meet, INTC bit 2,
 * enabled by ali-hdmi when it sets a mode) decides which picture the next field shows; a replaced slot is
 * handed back one field later, when the sync in between has taken the new addresses.
 *
 * Like the firmware, every VP access is followed by two dummy reads of 0xB8000000 (chips 0x10050/0x10051).
 *
 * Interfaces: /dev/alivpo (include/uapi/linux/ali-vpo.h: the stream - CONFIG picture size, crop, codec, deinterlacer,
 * colour space, background, aspect; ENABLE start/stop; QUEUE, read()/poll() of released slots, STATUS, FLUSH,
 * CLOCK, STC) and the layer's attributes on the platform device, /sys/devices/platform/ali-vpo/ (the same set as
 * ali-gma's), kept across streams and opens:
 *   enable       1 shown / 0 hidden: the layer is off but the stream runs on (pictures are taken, timed and handed
 *                back as when shown); the layer shows when this is 1, the stream is enabled and has a picture
 *   alpha        0..255 global alpha (255 = opaque), from the next field
 *   window       "x y w h" in output pixels (x, y may be negative and the window may stick out of the screen: the
 *                visible part is shown), or "auto" (the whole output, follows the output mode).  One write changes
 *                the whole window at the next field, without a new CONFIG (the filters are rebuilt only for a new
 *                size).  A fixed window that does not suit a new output or stream falls back to auto.
 *   crop         "x y w h" in coded picture pixels: the shown part of the picture, or "off" (the whole picture).  A
 *                crop that does not fit a new stream falls back to off.
 *   background   0xYYCbCr, the colour around the window (and in the bars of letterbox); default 0x108080 (black)
 *   aspect       stretch (fill the window) | letterbox (the whole picture, bars) | panscan (fill the window, crop the
 *                excess, centred).  Needs the picture's display aspect (CONFIG dar); without it: stretch.
 *   deint        auto | weave | bob | maf: the deinterlacer for interlaced pictures on progressive output.  auto: maf,
 *                but bob for H.264 wider than SD (the display's MAF breaks up 1080i H.264); from the next picture
 *   delay        lip-sync delay in ms, -10000..10000: added to every pts of ALI_VPO_SYNC pictures, video later (+)
 *                or earlier (-); kept across streams
 *   layer_order  0xB80061E8 bits 13..0, hex, the depth of each layer (video 1..0, GMA layer 1 5..4, GMA layer 0
 *                9..8, AUXP 13..12; each of 0..3 once): the one entry for all layers, ali_display_set_layer_order()
 */
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/dma-mapping.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_data/ali-av.h>
#include <linux/platform_data/ali-display.h>
#include <linux/platform_data/ali-idle.h>
#include <linux/platform_data/ali-video-pool.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <asm/addrspace.h>

#include <uapi/linux/ali-vpo.h>

/* offsets from VOU = 0x18006000 (VP = VOU + 0x100) */
#define VOU_ISR		0x004		/* [5:0] enables, [13:8] status (write 1 to clear), [20:16] state */
#define ISR_LM1		BIT(4)		/* line meet in field 1 (top) / progressive frame */
#define ISR_LM2		BIT(5)		/* line meet in field 2 (bottom) */
#define VP_YH_INIT	0x100
#define VP_YV_PH_T	0x104
#define VP_CH_INIT	0x108
#define VP_CV_PH_T	0x10C
#define VP_YH_STEP	0x110
#define VP_YV_STEP	0x114
#define VP_CH_STEP	0x118
#define VP_CV_STEP	0x11C
#define VP_Y_LAST	0x134
#define VP_C_LAST	0x138
#define VP_MAF		0x160
#define VP_Y_TOP	0x164
#define VP_Y_BOT	0x168
#define VP_C_TOP	0x16C
#define VP_C_BOT	0x170
#define VP_CROP	0x174
#define VP_MB		0x178		/* [7:0] width in MB, [14:8] end MB row, [24:16] stride (vpo_stride), [31:25] end MB column */
#define VP_CROP_END	0x17C
#define VP_WIN_X	0x180
#define VP_WIN_Y	0x184
#define VP_BG		0x188
#define VP_CTRL		0x190
#define CTRL_HOLD	BIT(0)
#define CTRL_TILE	(3 << 1)	/* 0 MPEG-2, 1 H.264 */
#define CTRL_B3		BIT(3)
#define CTRL_DIT	BIT(4)
#define CTRL_VTAP2	(BIT(6) | BIT(7))
#define CTRL_CFMT	(7 << 9)	/* 0 = 4:2:0 */
#define CTRL_DUPCOEF	BIT(16)
#define CTRL_FETCH	(3 << 17)	/* 0 field, 1 frame, 2 MAF */
#define CTRL_MP_ON	BIT(21)
#define CTRL_PREV	BIT(24)
#define CTRL_CSC10	BIT(28)		/* 10-bit colour path with the table at +0x500 (A54 mode 1, unused) */
#define CTRL_CSC	BIT(29)		/* 3x3 matrix at +0x518 and offsets at +0x530 */
#define VP_FIELD	0x194		/* b0: source field for field fetch */
#define VP_ALPHA	0x19C		/* b15 enable, [7:0] value */
#define VP_YV_PH_B	0x1C8
#define VP_CV_PH_B	0x1CC
#define VP_PREV_Y	0x1F4		/* previous picture's luma, both (MAF) */
#define VP_PREV_Y2	0x1F8
#define VP_VC1		0x1E0
#define VP_COEF		0x1E4

#define COEF_BLK	0x6E8		/* bytes the engine fetches from VP_COEF */
#define QLEN		8
#define NVAR		2		/* geometry variants: 0 frame fetch, 1 field fetch */
#define CLK_MASK	(BIT_ULL(33) - 1)	/* 33-bit 90 kHz clock and pts */
#define CLK_STALL_NS	400000000U	/* a longer gap between two field interrupts counts as this */
#define CLK_DELAY_MAX	(10 * 90000)	/* sysfs delay, +/- 10 s */
#define SYNC_EARLY_MAX	(10 * 90000)	/* a SYNC picture this far early is shown, not held for ever */
#define FIELD_TICKS_DEF	1800		/* output field period, 90 kHz (20 ms) until measured */

/* display aspect ALI_VPO_DAR_* as num:den (index = the DAR value; 0 unused) */
static const u32 dar_num[4] = { 1, 4, 16, 221 }, dar_den[4] = { 1, 3, 9, 100 };

/* ---- filter generator: integer port of the vendor firmware's generator, no FPU ---------------------------- */
typedef s32 q16;

/* 65536*cos(i*pi/512), i = 1..256, from the firmware table */
static const unsigned short ali_cos_q16[257] = {
	0x0000, /* [0] unused, treated as 0x10000 */
	0xffff, 0xfffb, 0xfff5, 0xffec, 0xffe1, 0xffd4, 0xffc4, 0xffb1,
	0xff9c, 0xff85, 0xff6b, 0xff4e, 0xff30, 0xff0e, 0xfeeb, 0xfec4,
	0xfe9c, 0xfe71, 0xfe43, 0xfe13, 0xfde1, 0xfdac, 0xfd74, 0xfd3b,
	0xfcfe, 0xfcc0, 0xfc7f, 0xfc3b, 0xfbf5, 0xfbad, 0xfb62, 0xfb15,
	0xfac5, 0xfa73, 0xfa1f, 0xf9c8, 0xf96e, 0xf913, 0xf8b4, 0xf854,
	0xf7f1, 0xf78c, 0xf724, 0xf6ba, 0xf64e, 0xf5df, 0xf56e, 0xf4fa,
	0xf484, 0xf40c, 0xf391, 0xf314, 0xf295, 0xf213, 0xf18f, 0xf109,
	0xf080, 0xeff5, 0xef68, 0xeed9, 0xee47, 0xedb3, 0xed1c, 0xec83,
	0xebe8, 0xeb4b, 0xeaab, 0xea0a, 0xe966, 0xe8bf, 0xe817, 0xe76c,
	0xe6bf, 0xe610, 0xe55e, 0xe4aa, 0xe3f4, 0xe33c, 0xe282, 0xe1c6,
	0xe107, 0xe046, 0xdf83, 0xdebe, 0xddf7, 0xdd2d, 0xdc62, 0xdb94,
	0xdac4, 0xd9f2, 0xd91e, 0xd848, 0xd770, 0xd696, 0xd5ba, 0xd4db,
	0xd3fb, 0xd318, 0xd234, 0xd14d, 0xd065, 0xcf7a, 0xce8e, 0xcd9f,
	0xccae, 0xcbbc, 0xcac7, 0xc9d1, 0xc8d9, 0xc7de, 0xc6e2, 0xc5e4,
	0xc4e4, 0xc3e2, 0xc2de, 0xc1d8, 0xc0d1, 0xbfc7, 0xbebc, 0xbdaf,
	0xbca0, 0xbb8f, 0xba7d, 0xb968, 0xb852, 0xb73a, 0xb620, 0xb505,
	0xb3e8, 0xb2c9, 0xb1a8, 0xb086, 0xaf62, 0xae3c, 0xad14, 0xabeb,
	0xaac1, 0xa994, 0xa866, 0xa736, 0xa605, 0xa4d2, 0xa39e, 0xa268,
	0xa130, 0x9ff7, 0x9ebc, 0x9d80, 0x9c42, 0x9b03, 0x99c2, 0x9880,
	0x973c, 0x95f7, 0x94b0, 0x9368, 0x921f, 0x90d4, 0x8f88, 0x8e3a,
	0x8ceb, 0x8b9a, 0x8a49, 0x88f6, 0x87a1, 0x864c, 0x84f5, 0x839c,
	0x8243, 0x80e8, 0x7f8c, 0x7e2f, 0x7cd0, 0x7b70, 0x7a10, 0x78ad,
	0x774a, 0x75e6, 0x7480, 0x731a, 0x71b2, 0x7049, 0x6edf, 0x6d74,
	0x6c08, 0x6a9b, 0x692d, 0x67be, 0x664e, 0x64dd, 0x636b, 0x61f8,
	0x6084, 0x5f0f, 0x5d99, 0x5c22, 0x5aaa, 0x5932, 0x57b9, 0x563e,
	0x54c3, 0x5348, 0x51cb, 0x504d, 0x4ecf, 0x4d50, 0x4bd1, 0x4a50,
	0x48cf, 0x474d, 0x45cb, 0x4447, 0x42c3, 0x413f, 0x3fba, 0x3e34,
	0x3cae, 0x3b27, 0x399f, 0x3817, 0x368e, 0x3505, 0x337c, 0x31f1,
	0x3067, 0x2edc, 0x2d50, 0x2bc4, 0x2a38, 0x28ab, 0x271e, 0x2590,
	0x2402, 0x2274, 0x20e5, 0x1f56, 0x1dc7, 0x1c38, 0x1aa8, 0x1918,
	0x1787, 0x15f7, 0x1466, 0x12d5, 0x1144, 0x0fb3, 0x0e21, 0x0c90,
	0x0afe, 0x096c, 0x07da, 0x0648, 0x04b6, 0x0324, 0x0192, 0x0000,
};
static const q16 ali_band_amp[4] = { 0x10000, 0x10000, 0, 0 };

struct coef_scratch {
	q16 h32[32 * 8 + 1];
	s16 h[32 * 8 + 1];
};

static q16 fmul(q16 a, q16 b)
{
	return (q16)(((s64)a * b) >> 16);
}

/* 1/x, 16.16 (normalise to [0.5, 1), two Newton steps) */
static q16 frecip(q16 x)
{
	u32 a = x < 0 ? -(u32)x : (u32)x;
	int k, sh, i;
	q16 m, y, e;

	if (a & 0x40000000) {
		k = 1;
	} else {
		for (k = 2; k != 32; k++)
			if (a & (0x40000000u >> (k - 1)))
				break;
		if (k == 32)
			return x >= 0 ? 0x7fffffff : (q16)0x80000000;
	}
	sh = 16 - k;
	m = sh < 1 ? (q16)(a << -sh) : (q16)a >> sh;
	y = 0x2ed9e - 2 * m;
	for (i = 0; i < 2; i++) {
		e = 0x20000 - fmul(m, y);
		y = fmul(y, e);
	}
	y = sh < 1 ? (q16)((u32)y << -sh) : y >> sh;
	return x < 0 ? -y : y;
}

/* cos(pi * a / 65536) */
static q16 fcos(q16 a)
{
	s32 u = (a < 0 ? -a : a) & 0x1ffff, i, c0, c1, r, neg = 0;

	if (u > 0xffff)
		u = 0x20000 - u;
	if (u > 0x8000) {
		u = 0x10000 - u;
		neg = 1;
	}
	i = u >> 7;
	c0 = i ? ali_cos_q16[i] : 0x10000;
	c1 = i == 0x100 ? -(s32)ali_cos_q16[255] : ali_cos_q16[i + 1];
	r = ((0x80 - (u & 0x7f)) * c0 + c1 * (u & 0x7f) + 0x40) >> 7;
	return neg ? -r : r;
}

/* sin(pi x) / (pi x); 0x517c = 1/pi */
static q16 fsinc(q16 x)
{
	if (!x)
		return 0x10000;
	return fmul(fcos(0x8000 - x), fmul(frecip(x), 0x517c));
}

/* piecewise-linear ideal low pass, band edge fc/2 (0x8000 = Nyquist) */
static void design(q16 *h, q16 fc, int n)
{
	const q16 *A = ali_band_amp;
	q16 F[4] = { 0, fc >> 1, fc >> 1, 0x8000 };
	int odd = n % 2, half = n / 2, k, j;
	q16 acc = 0, *c = h + half + odd;

	memset(h, 0, n * sizeof(*h));
	for (k = 0; k < 4; k += 2) {
		q16 slope = fmul(A[k + 1] - A[k], frecip(F[k + 1] - F[k]));
		q16 icpt = A[k] - fmul(slope, F[k]);
		q16 f0 = F[k], f1 = F[k + 1];

		if (odd)
			acc += fmul(slope >> 1, fmul(f1, f1) - fmul(f0, f0)) + fmul(icpt, f1 - f0);
		for (j = 0; j < half; j++) {
			q16 t = (j << 16) + (odd ? 0x10000 : 0x8000);
			q16 dc = fcos(fmul(t, f1) << 1) - fcos(fmul(t, f0) << 1);
			q16 v1 = fmul(f1, icpt + fmul(slope, f1));
			q16 s1 = fsinc(fmul(t * 2, f1));
			q16 v0 = fmul(f0, icpt + fmul(slope, f0));
			q16 s0 = fsinc(fmul(t * 2, f0));
			q16 q = fmul(fmul(slope, 0x67c), dc);	/* 1/(4 pi^2) */

			c[j] += (fmul(v1, s1) - fmul(v0, s0)) + fmul(q, frecip(fmul(t, t)));
		}
	}
	if (!odd) {
		for (j = 0; j < half; j++)
			h[(n - 1) / 2 - j] = h[n / 2 + j];
	} else {
		h[n / 2] = acc;
		for (j = 0; j < half; j++)
			h[n / 2 - j - 1] = h[n / 2 + j + 1];
	}
	for (j = 0; j < n; j++)
		h[j] <<= 1;
}

/* round half to even */
static s16 fround(q16 v)
{
	u32 a = v < 0 ? -(u32)v : (u32)v, i = a >> 16, f = a & 0xffff;

	if (f > 0x8000 || (f == 0x8000 && (i & 1)))
		i++;
	return (s16)(v < 0 ? -(s32)i : (s32)i);
}

/* Windowing, per-phase normalisation, quantisation and sum fix that follow the sinc table */
static void gen(int in, int out_sz, int phases, int taps, q16 cutoff, int bits, q16 *h32, s16 *out)
{
	int n = phases * taps + 1, i, p, t;
	q16 fc, rw;

	if (out_sz < in)
		fc = fmul(frecip(phases << 16), frecip(in << 16) * out_sz);
	else
		fc = frecip(phases << 16);
	design(h32, fmul(fc, cutoff), n);
	rw = frecip((n - 1) << 16);
	for (i = 0; i < n; i++)
		h32[i] = fmul(h32[i], fsinc(fmul(i * 0x20000, rw) - 0x10000));
	for (p = 0; p < phases; p++) {
		q16 s = 0, r;

		for (t = 0; t < taps; t++)
			s += h32[p + t * phases];
		r = frecip(s);
		for (t = 0; t < taps; t++)
			h32[p + t * phases] = fmul(h32[p + t * phases], r);
	}
	for (i = 0; i < n; i++)
		out[i] = fround(h32[i] << bits);
	for (p = 0; p < phases; p++) {
		s16 *c = &out[p + (taps >> 1) * phases], *d = &out[p + ((taps >> 1) - 1) * phases];
		int s = 0, one = 1 << bits, v;

		for (t = 0; t < taps; t++)
			s += out[p + t * phases];
		v = *c;
		if (s != one) {
			int diff = one - s;

			if (*d < v)
				*c += diff;
			else if (*c < *d)
				*d += diff;
			else {
				*c += (diff + 1) / 2;
				*d += diff / 2;
			}
			v = *c;
		}
		if (v > one) {
			int e = v - one;

			*c -= e;
			*d += e;
		} else if (*d > one) {
			int e = *d - one;

			*d -= e;
			*c += e;
		}
	}
}

/* 32 phases, phase-major, taps reversed; a 2-tap table is padded to 4 (0, c0, c1, 0) */
static void coef_table(struct coef_scratch *s, int in, int out_sz, int taps, q16 cutoff, s16 *dst)
{
	int p, t;

	gen(in, out_sz, 32, taps, cutoff, 8, s->h32, s->h);
	for (p = 0; p < 32; p++) {
		if (taps == 2)
			*dst++ = 0;
		for (t = 0; t < taps; t++)
			*dst++ = s->h[p + (taps - 1 - t) * 32];
		if (taps == 2)
			*dst++ = 0;
	}
}

/* ---- deinterlacer motion map: ports of the vendor firmware, bit-exact against it under emulation --------------- */
/*
 * Motion map for the DE deinterlacer: port of the vendor firmware routine (HD, pictures above 720x576).
 * in:  the VE's flag map, per macroblock row 8 words of 2-bit codes (MB c: word c/16, bits (c%16)*2),
 *      rows * 32 bytes; value 2 = "moving" candidate (3 and 0/1 are other classes);
 * out: per row 8 words, words 0..3 = A bits, words 4..7 = B bits, bit k of word g = macroblock 32g + k.
 *      static MB: A = 1, B = 1; moving: A = 0, B = 0; code 3: A = 0, B = 1.
 * A moving candidate counts as moving only when both horizontal neighbours are candidates too (isolated
 * ones are noise), the row ends use their inner neighbour.  A frame with more than 5000 non-candidate MBs
 * and more than 14 rows without a moving run is taken as static: the whole map becomes 0xFF.
 */
static void maf_map_hd(const u32 *in, u32 *out, unsigned int cols, unsigned int rows)
{
	u8 t[130], u[130];
	unsigned int r, i, g, quiet_rows = 0, quiet_mbs = 0;

	for (r = 0; r < rows; r++, in += 8, out += 8) {
		bool run = false;

		for (i = 0; i < cols; i++)
			t[i] = in[i >> 4] >> ((i & 15) * 2) & 3;
		t[cols] = t[cols - 1];
		for (i = 0; i < cols; i++) {
			u8 prev = t[i ? i - 1 : 0], cur = t[i], next = t[i + 1];

			if (cur != 2) {
				quiet_mbs++;
				u[i] = cur;
			} else if (prev == 2 && next == 2) {
				run = true;
				u[i] = 2;
			} else {
				u[i] = 1;
			}
		}
		if (!run)
			quiet_rows++;
		for (g = 0; g * 32 < cols; g++) {
			u32 a = 0, b = 0;
			unsigned int n = min(32u, cols - g * 32);

			for (i = 0; i < n; i++) {
				u8 x = u[g * 32 + i];

				if (!(x & 2)) {
					a |= 1u << i;
					b |= 1u << i;
				} else {
					b |= (u32)(x & 1) << i;
				}
			}
			out[g] = a;
			out[4 + g] = b;
		}
	}
	if (quiet_mbs > 5000 && quiet_rows > 14)
		memset(out - 8 * rows, 0xff, rows * 32);
}

/*
 * The same for pictures up to 720x576: a 3x3 neighbourhood
 * decides, with thresholds per picture region (3x3 regions, a 4 MB border) that adapt to the picture: the
 * ratio of non-moving to moving macroblocks in the region scales the starting thresholds (5; 2 in the bottom
 * regions), capped at 5.  A moving candidate stays moving only if enough of its neighbourhood is moving
 * (hi), a static one turns moving when almost all of it is (9 - lo).  Reads beyond the last column give 0 (the
 * firmware reads stale buffer bytes there: only the run test of the last two columns is affected).
 * The region borders are as the firmware's, including its off-by-one differences between counting and use.
 */
static inline u8 maf_tv(const u32 *in, int r, int c, int cols, int rows)
{
	if (r < 0)
		r = 0;
	if (r >= rows)
		r = rows - 1;
	if (c > cols)
		return 0;
	if (c == cols)
		c = cols - 1;
	return in[r * 8 + (c >> 4)] >> ((c & 15) * 2) & 3;
}

static unsigned int maf_region(int row1, int col, int cols, int rows)
{
	int rc = row1 < 4 ? 0 : row1 <= rows - 5 ? 1 : 2;
	int cc = col < 4 ? 0 : col <= cols - 5 ? 1 : 2;

	return rc * 3 + cc;
}

static void maf_map_sd(const u32 *in, u32 *out, unsigned int ucols, unsigned int urows)
{
	const int cols = ucols, rows = urows;
	u32 stat[9], mov[9], hi[9] = { 5, 5, 5, 5, 5, 5, 2, 2, 2 }, lo[9];
	u8 u[130];
	int y, x, k, g;

	for (k = 0; k < 9; k++)
		stat[k] = mov[k] = 1;
	for (y = 0; y < rows; y++)
		for (x = 0; x < cols; x++) {
			int rc = y < 4 ? 0 : y < rows - 5 ? 1 : 2, cc = x < 4 ? 0 : x < cols - 5 ? 1 : 2;

			if (maf_tv(in, y, x, cols, rows) == 2)
				mov[rc * 3 + cc]++;
			else
				stat[rc * 3 + cc]++;
		}
	for (k = 0; k < 9; k++) {
		u32 s = stat[k], m = mov[k], v;

		if (k == 4)
			v = (u32)((int)((s << 17) / m) * (int)hi[4]) >> 13;
		else if (k >= 6)
			v = (u32)((int)(s * 0x30000) / (int)m * (int)hi[k]) >> 15;
		else
			v = (u32)((int)((s << 16) / m) * (int)hi[k]) >> 15;
		hi[k] = v > 5 ? 5 : v;
		lo[k] = 9 - hi[k];
	}

	for (y = 0; y < rows; y++, out += 8) {
		int row1 = y + 1;

		for (x = 0; x < cols; x++) {
			u8 center = maf_tv(in, y, x, cols, rows);
			int c, r, d = 0;
			unsigned int reg = maf_region(row1, x, cols, rows);

			for (c = -1; c <= 1; c++)
				for (r = -1; r <= 1; r++)
					d += maf_tv(in, y + r, x + c < 0 ? 0 : x + c, cols, rows) == 2;
			if (x == 0) {
				if (center == 2)
					u[x] = d < (int)hi[reg] ? 1 : 2;
				else
					u[x] = 9 - d < (int)lo[reg] ? 2 : center;
			} else {
				bool l = maf_tv(in, y, x - 1, cols, rows) == 2, rr = maf_tv(in, y, x + 1, cols, rows) == 2;
				bool r3 = maf_tv(in, y, x + 3, cols, rows) == 2;

				if (center == 2) {
					if (d < (int)hi[reg])
						u[x] = (l ? 2 : 1) + rr + r3 + l < 3 ? 1 : 2;
					else
						u[x] = 2;
				} else if (9 - d < (int)lo[reg]) {
					if (row1 > rows - 5 || row1 < 4)
						u[x] = (!l ? 2 : 1) + !rr + !r3 + !l > 2 ? center : 2;
					else
						u[x] = 2;
				} else {
					u[x] = center;
				}
			}
		}
		for (g = 0; g * 32 < cols; g++) {
			u32 a = 0, b = 0;
			int n = min(32, cols - g * 32), i;

			for (i = 0; i < n; i++) {
				u8 v = u[g * 32 + i];

				if (!(v & 2)) {
					a |= 1u << i;
					b |= 1u << i;
				} else {
					b |= (u32)(v & 1) << i;
				}
			}
			out[g] = a;
			out[4 + g] = b;
		}
	}
}

/* the non-filter part of the block for chip 0x10051 (deinterlacer parameters at +0x540) */
static const u32 blk_dit[9] = {
	0x2C081428, 0x1E18110A, 0x000A2D26, 0x160B2821, 0x4206030F,
	0x2D202D20, 0x210B0906, 0x04CC120B, 0x0000B40F,
};
static const u32 blk_578[2] = { 0x0A100009, 0x0C100009 };

/*
 * Colour matrices to BT.709 (contrast 0x100, brightness 0: offsets 0), Q8, rows = Y, Cb, Cr out.
 * The firmware's keys (input matrix, input primaries) -> (BT.709, BT.709): (0, 2) plain BT.601, (0, 0) PAL,
 * (0, 1) NTSC material.  Stored in the block as 12-bit values, rows padded to four halfwords.
 */
static const s16 csc_601[9] = { 256, -30, -53, 0, 261, 29, 0, 19, 262 };
static const s16 csc_625[9] = { 262, -29, -48, 0, 251, 24, 1, 21, 275 };
static const s16 csc_525[9] = { 262, -22, -51, 0, 258, 28, 0, 14, 241 };

static void csc_fill(u32 *blk, const s16 *m)
{
	u16 *d = (u16 *)(blk + 0x518 / 4);
	int r, c;

	for (r = 0; r < 3; r++)
		for (c = 0; c < 3; c++)
			d[4 * r + c] = m[3 * r + c] & 0xfff;
}

/*
 * The VP_COEF block: +0x000 Y vertical 32x4, +0x100 C vertical 32x4 (C3503D: fixed),
 * +0x200 Y horizontal 32x8, +0x400 C horizontal 32x4, +0x500.. colour matrix (+0x518 3x3, used with VP_CTRL
 * b29 = CTRL_CSC for the BT.601 spaces, csc_fill; the 10-bit table of b28 is unused),
 * +0x540 deinterlacer, +0x578 two words.  blk: 0x6E8 bytes, built in RAM and copied to the uncached slot.
 */
static void coef_block(struct coef_scratch *s, u32 *blk, int crop_w, int dst_w, int src_v, int dst_h, q16 vcut)
{
	s16 *b = (s16 *)blk;
	int p;

	memset(blk, 0, COEF_BLK);
	coef_table(s, crop_w, dst_w, 8, 0x10000, b + 0x100);
	coef_table(s, src_v, dst_h, 4, vcut, b + 0x000);
	coef_table(s, crop_w, dst_w, 4, 0x10000, b + 0x200);
	for (p = 0; p < 32; p++) {
		b[0x80 + 4 * p + 0] = 28;
		b[0x80 + 4 * p + 1] = 100;
		b[0x80 + 4 * p + 2] = 100;
		b[0x80 + 4 * p + 3] = 28;
	}
	memcpy(blk + 0x540 / 4, blk_dit, sizeof(blk_dit));
	memcpy(blk + 0x578 / 4, blk_578, sizeof(blk_578));
}

/* ---- geometry --------------------------------------------------------------------------------------------- */
struct vpo_var {			/* what depends on frame (0) or field (1) fetch */
	u32 ystep, cstep;		/* VP_YV_STEP, VP_CV_STEP */
	u32 ph[2][4];			/* [bottom source field] VP_YV_PH_T, VP_YV_PH_B, VP_CV_PH_T, VP_CV_PH_B */
};

struct vpo_geo {
	int set;			/* coefficient blocks ALI_DE_COEF(2 * set + variant) */
	u32 yh_init, ch_init, yh_step, ch_step, last, crop, crop_end, mb, win_x, win_y, bg, tile, csc;
	bool hidden;			/* the window is off the screen: layer off */
	struct vpo_var var[NVAR];
};

struct vpo_pic {
	u32 slot, y, c, flags, fields;
	u32 maf;			/* phys of the picture's motion map, 0 = none */
	u64 pts;
};

struct vpo {
	struct device *dev;
	void __iomem *vou, *dummy;
	int irq;
	struct miscdevice misc;
	struct notifier_block nb;
	struct mutex mlock;		/* process side: config, open */
	spinlock_t lock;		/* everything below, against the interrupt */
	wait_queue_head_t wait;
	bool opened;

	struct ali_vpo_config cfg;	/* the stream (dst_*, alpha, order, crop, background, aspect ignored: sysfs) */
	struct ali_display_output out;
	/* sysfs window (v->mlock); alpha and visible also under lock (the interrupt reads them) */
	bool win_auto;
	int win_x, win_y;
	unsigned int win_w, win_h;
	bool crop_on;			/* sysfs crop (v->mlock) */
	unsigned int crop_x, crop_y, crop_w, crop_h;
	u32 bg;				/* sysfs background, 0x00YYCbCr (v->mlock) */
	u8 aspect;			/* sysfs aspect, ALI_VPO_ASPECT_* (v->mlock) */
	u8 deint;			/* sysfs deint: ALI_VPO_DEINT_* or DEINT_AUTO (lock; the interrupt reads it) */
	s32 delay;			/* sysfs delay, 90 kHz ticks (lock) */
	unsigned int alpha;		/* 0..255 */
	bool visible;			/* sysfs enable */
	struct coef_scratch scratch;
	u32 blk[COEF_BLK / 4];
	int active_set;			/* the set the engine reads */
	/* field interrupts until the set used before the last switch is free: VP_COEF written in a field handler takes
	 * effect at the next field, so the engine may still fetch the old set meanwhile (vpo_build waits; lock) */
	unsigned int set_settle;
	u32 built_key[6];		/* what the filter blocks of set built_set were made for */
	int built_set;			/* -1 = none */
	struct vpo_geo geo, pend;
	bool geo_pending, geo_valid;

	bool enabled;
	struct vpo_pic q[QLEN];
	unsigned int qhead, qlen;
	struct vpo_pic cur;
	bool have_cur;
	unsigned int left, shown;	/* fields left / shown of the current picture */
	int hw_var;			/* mode in the registers (0 weave/frame, 1 bob, 2 MAF), -1 = none */
	bool prev_valid;		/* the picture shown before cur is held as the deinterlacer's history */
	u32 prev_slot, prev_y;
	u32 mafbuf[8 * 72];		/* motion map being built (process context, v->mlock) */
	u32 retire, retire_next;	/* slot masks: off screen after the next field / the one after */
	u32 busy;			/* slots queued, shown or retiring */
	u32 rel[16];
	unsigned int rel_head, rel_len;
	u32 vsyncs;
	u64 vsync_ns;
	u64 shown_pts;

	/* ALI_VPO_SYNC timing, all under lock */
	struct ali_vpo_clock clk;	/* ALI_VPO_IOCCLOCK */
	bool clk_run, stc_ok;		/* FREE clock started / clock valid at this field */
	bool clk_hold;			/* FREE clock held by ALI_VPO_IOCSTC */
	u64 stc, clk_ns;		/* 90 kHz clock at this field; ktime of its last update */
	u32 clk_rem;			/* ns * 9 not yet counted in ticks (mod 100000) */
	u32 field_ticks;		/* output field period, 90 kHz */
	u32 dropped, repeated;
};

/*
 * VP_MB stride field: the source's tile columns.  MPEG-2 frames (ali-ve) are tiles of 32 px x 16 lines, so the
 * stride is the width in 32 px; H.264 frame stores (avc.c, h264_a54_hal.md 4.1) are tiles of 16 px x 32 lines and
 * with the H.264 mapping bit the field counts those: the width in macroblocks.  (Width / 32 there made each row step
 * half a tile row: 1920 and 320 px showed tile-row halves 1 2, 2 3, 3 4 ...; 720 px, 45 MB = 22.5, drifted.)
 */
static unsigned int vpo_stride(const struct ali_vpo_config *c)
{
	return c->codec == ALI_VPO_CODEC_H264 ? ALIGN(c->width, 16) / 16 : ALIGN(c->width, 32) / 32;
}


static struct vpo *vpo_state;

/* linux/platform_data/ali-av.h: slots the layer still holds (ali-ve's ALI_VE_IOCSLOTS) */
u32 ali_vpo_busy_slots(void)
{
	struct vpo *v = READ_ONCE(vpo_state);
	unsigned long flags;
	u32 busy;

	if (!v)
		return 0;
	spin_lock_irqsave(&v->lock, flags);
	busy = v->busy;
	spin_unlock_irqrestore(&v->lock, flags);
	return busy;
}
EXPORT_SYMBOL_GPL(ali_vpo_busy_slots);

static void vp_wr(struct vpo *v, unsigned int o, u32 val)
{
	writel(val, v->vou + o);
	(void)readl(v->dummy);
	(void)readl(v->dummy);
}

static u32 vp_rd(struct vpo *v, unsigned int o)
{
	u32 r = readl(v->vou + o);

	(void)readl(v->dummy);
	(void)readl(v->dummy);
	return r;
}

static void vp_rmw(struct vpo *v, unsigned int o, u32 clr, u32 set)
{
	vp_wr(v, o, (vp_rd(v, o) & ~clr) | set);
}

/* scaler number formats (vendor reference mini_SCALE_*) */
static u32 enc_h(u32 s)		/* 16.16: int 5 b @0, frac[10:0] @8, frac[15:11] @24 */
{
	return ((s >> 11) & 0x1f) << 24 | (s & 0x7ff) << 8 | ((s >> 16) & 0x1f);
}

static u32 enc_v(u32 s)		/* 4.12: int 6 b @0, frac[6:0] @8, frac[11:7] @24 */
{
	return ((s >> 7) & 0x1f) << 24 | (s & 0x7f) << 8 | ((s >> 12) & 0x3f);
}

static u32 enc_vphase(s32 s)	/* signed 4.12: int 5 b @0, sign @5 */
{
	return ((s >> 7) & 0x1f) << 24 | (s & 0x7f) << 8 | ((s >> 12) & 0x1f) | (((u32)s & 0x80000000) >> 26);
}

/* 4:2:0: initial vertical phases of luma/chroma for the top and bottom output field */
static void vphase(u32 *ph, s32 y, u32 vy, bool frame_based, bool prog_out, bool bot_src)
{
	s32 yo, ye = 0, co, ce = 0;

	if (!frame_based)
		y >>= 1;
	if (!frame_based) {
		yo = bot_src ? y - 0x800 : y;
		co = bot_src ? (y - 0x1400) >> 1 : (y - 0x400) >> 1;
		if (!prog_out) {
			ye = yo + (vy >> 1);
			ce = bot_src ? (ye - 0xc00) >> 1 : (ye - 0x400) >> 1;
		}
	} else {
		yo = y;
		co = (y - 0x800) >> 1;
		if (!prog_out) {
			ye = y + (vy >> 1);
			ce = (ye - 0x800) >> 1;
		}
	}
	ph[0] = enc_vphase(yo);
	ph[1] = enc_vphase(ye);
	ph[2] = enc_vphase(co);
	ph[3] = enc_vphase(ce);
}

/* the picture's luma tiles: 32 x 16 px (MPEG-2) or 16 x 32 px (H.264 frame stores: mbw x ceil(mbh / 2) x 512 B) */
static u32 luma_size(const struct ali_vpo_config *c)
{
	if (c->codec == ALI_VPO_CODEC_H264)
		return ALIGN(c->width, 16) * ALIGN(c->height, 32);
	return ALIGN(c->width, 32) * ALIGN(c->height, 16);
}

/* q = n / d for the aspect fit (process context); the divisor must fit 32 bits */
static int aspect_div(u64 n, u64 d, unsigned int *q)
{
	if (!d || d > U32_MAX)
		return -EINVAL;
	*q = div_u64(n, d);
	return 0;
}

/*
 * The scaler setup for both fetch variants, into g; the filter blocks are written into the set the engine is not
 * reading, unless only the position, alpha or background changed.  Process context (the generator needs ~2 KiB
 * of scratch and some milliseconds).
 *
 * The window may stick out of the screen: the scale stays that of the whole window (and so do the filters),
 * the visible part starts further into the picture - the crop moves to that macroblock and the rest of the
 * offset goes into the initial phases (horizontal 16.16, vertical 4.12).
 */
static int vpo_build(struct vpo *v, struct vpo_geo *g)
{
	const struct ali_vpo_config *c = &v->cfg;
	int ow = v->out.width, oh = v->out.height, dx, dy, dw, dh, vx0, vy0, vx1, vy1;
	unsigned int cx, cy, cw, ch, pw, ph, x0, y0, x1, y1, i;
	bool prog = !v->out.interlaced;
	u32 hy, hc, vfr, sx, sy, key[6];
	const s16 *csc;
	unsigned int cs;

	if (!c->width || !c->height || !ow || !oh)
		return -EINVAL;
	/* the picture proper: H.264 codes 1080 lines as 1088, the last 8 are not meant to be seen */
	pw = c->crop_w ? c->crop_w : c->width;
	ph = c->crop_w ? c->crop_h : c->height;
	cw = v->crop_on ? v->crop_w : pw;
	ch = v->crop_on ? v->crop_h : ph;
	cx = (v->crop_on ? v->crop_x : c->crop_x) & ~1;
	cy = (v->crop_on ? v->crop_y : c->crop_y) & ~1;
	cw &= ~1;
	ch &= ~3;			/* even lines in each field */
	dw = v->win_auto ? ow : (int)v->win_w & ~1;
	dh = v->win_auto ? oh : (int)v->win_h & ~3;
	dx = v->win_auto ? 0 : v->win_x & ~1;
	dy = v->win_auto ? 0 : v->win_y & ~1;
	if (c->dar != ALI_VPO_DAR_UNKNOWN && v->aspect != ALI_VPO_ASPECT_STRETCH) {
		/* the shown part is ka / la wide to high (display, square pixels in the picture's DAR) */
		u64 num = dar_num[c->dar], den = dar_den[c->dar];
		u64 ka = (u64)cw * num * ph, la = (u64)ch * den * pw;
		unsigned int q;

		if (v->aspect == ALI_VPO_ASPECT_LETTERBOX) {
			/* the largest centred window of that aspect */
			int w = dw, h = dh;

			if ((u64)dw * la > (u64)dh * ka) {
				if (aspect_div((u64)dh * ka, la, &q))
					return -EINVAL;
				w = q & ~1;
			} else {
				if (aspect_div((u64)dw * la, ka, &q))
					return -EINVAL;
				h = q & ~3;
			}
			dx = (dx + (dw - w) / 2) & ~1;
			dy = (dy + (dh - h) / 2) & ~1;
			dw = w;
			dh = h;
		} else {
			/* pan-scan: the window stays, the crop (centred) gets its aspect */
			if (ka * dh > la * dw) {
				if (aspect_div(la * dw, (u64)dh * num * ph, &q))
					return -EINVAL;
				cx = (cx + (cw - q) / 2) & ~1;
				cw = q & ~1;
			} else {
				if (aspect_div(ka * dh, den * pw * dw, &q))
					return -EINVAL;
				cy = (cy + (ch - q) / 2) & ~1;
				ch = q & ~3;
			}
		}
	}
	if (cw < 16 || ch < 16 || cx + cw > c->width || cy + ch > c->height)
		return -EINVAL;
	if (dw < 16 || dh < 16 || dw > 4 * ow || dh > 4 * oh)
		return -EINVAL;
	if (cw > 8 * dw || ch > 8 * dh)	/* the fetch cannot keep up with more */
		return -ERANGE;
	if (vpo_stride(c) > 0x1ff || luma_size(c) * 3 / 2 > ALI_FRAME_SIZE)
		return -EINVAL;

	cs = c->colorspace;
	if (cs == ALI_VPO_CS_AUTO)
		cs = c->height > 576 ? ALI_VPO_CS_BT709 : c->height > 480 ? ALI_VPO_CS_BT601_625 : ALI_VPO_CS_BT601_525;
	csc = cs == ALI_VPO_CS_BT601 ? csc_601 : cs == ALI_VPO_CS_BT601_625 ? csc_625 :
	      cs == ALI_VPO_CS_BT601_525 ? csc_525 : NULL;
	key[0] = cw;
	key[1] = ch;
	key[2] = dw;
	key[3] = dh;
	key[4] = prog;
	key[5] = cs;
	if (v->built_set == v->active_set && !memcmp(key, v->built_key, sizeof(key)))
		g->set = v->active_set;
	else
		g->set = !v->active_set;

	hy = (cw << 16) / dw;
	hc = ((cw >> 1) << 16) / dw;
	vfr = (ch << 12) / dh;		/* source frame lines per output frame line, 4.12 */
	/* visible part of the window */
	vx0 = max(dx, 0);
	vy0 = max(dy, 0);
	vx1 = min(dx + dw, ow);
	vy1 = min(dy + dh, oh);
	g->hidden = vx1 - vx0 < 16 || vy1 - vy0 < 8;
	if (g->hidden) {		/* program something valid, the layer is off */
		dx = dy = vx0 = vy0 = 0;
		vx1 = min(dw, ow);
		vy1 = min(dh, oh);
	}
	/* where it starts in the picture: macroblock-aligned crop + sub-macroblock phase */
	sx = (cx << 16) + (vx0 - dx) * hy;
	sy = (cy << 12) + (vy0 - dy) * vfr;
	x0 = (sx >> 16) & ~1;
	y0 = (sy >> 12) & ~3;
	x1 = vx1 == dx + dw ? cx + cw : min(cx + cw, (u32)(((u64)sx + (u64)(vx1 - vx0) * hy + 0xffff) >> 16) + 4);
	y1 = vy1 == dy + dh ? cy + ch : min(cy + ch, (u32)(((u64)sy + (u64)(vy1 - vy0) * vfr + 0xfff) >> 12) + 4);
	x1 = min(ALIGN(x1, 2), cx + cw);
	y1 = min(ALIGN(y1, 4), cy + ch);
	sx -= (x0 & ~15) << 16;		/* phase from the crop's macroblock column */
	sy -= (y0 & ~15) << 12;

	g->yh_step = enc_h(hy);
	g->ch_step = enc_h(hc);
	g->yh_init = (dw == ow && cw == dw && !sx) ? 0 : enc_h(sx);
	g->ch_init = enc_h(sx >> 1);
	g->last = ((vx1 - 1) & 0x7ff) << 16;
	g->crop = (x0 >> 4) | (y0 >> 4) << 16;
	g->crop_end = ((y0 & 15) + y1 - y0) << 16 | ((x0 & 15) + x1 - x0);
	g->mb = (((x0 & 15) + x1 - x0 + 15) >> 4 & 0xff) | (((y1 + 15) >> 4) & 0x7f) << 8 |
		(vpo_stride(c) & 0x1ff) << 16 | (((x1 + 15) >> 4) & 0x7f) << 25;
	g->win_x = vx0 << 16 | (vx1 - 1);
	g->win_y = vy0 << 16 | (vy1 - 1);
	g->bg = v->bg & 0xffffff;
	g->tile = c->codec == ALI_VPO_CODEC_H264 ? 1 << 1 : 0;
	g->csc = csc ? CTRL_CSC : 0;

	for (i = 0; i < NVAR; i++) {
		bool frame = i == 0;
		u32 src_v = frame ? ch : ch / 2, dst_v = prog ? dh : dh / 2;
		u32 vy = (src_v << 12) / dst_v, vc = ((src_v >> 1) << 12) / dst_v;
		void __iomem *dst = (void __iomem *)CKSEG1ADDR(ali_pool_phys(ALI_DE_COEF(2 * g->set + i)));
		struct vpo_var *var = &g->var[i];

		var->ystep = enc_v(vy);
		var->cstep = enc_v(vc);
		vphase(var->ph[0], sy, vy, frame, prog, false);
		vphase(var->ph[1], sy, vy, frame, prog, true);
		if (g->set == v->active_set)
			continue;
		coef_block(&v->scratch, v->blk, cw, dw, src_v, dh, ch == dh ? 0x10000 : 0xa666);
		if (csc)
			csc_fill(v->blk, csc);
		__iowrite32_copy(dst, v->blk, COEF_BLK / 4);
	}
	if (g->set != v->active_set) {
		memcpy(v->built_key, key, sizeof(key));
		v->built_set = g->set;
	}
	return 0;
}

/*
 * (re)build and hand the geometry to the interrupt, which takes it at the next field; v->mlock held.  On an error
 * nothing changed (vpo_build refuses before it touches v->pend or a filter set).
 */
static int vpo_apply_config(struct vpo *v)
{
	unsigned long flags;
	unsigned int i, settle;
	bool was;
	int ret;

	spin_lock_irqsave(&v->lock, flags);
	was = v->geo_pending;
	v->geo_pending = false;		/* the interrupt must not take a set we are rewriting */
	spin_unlock_irqrestore(&v->lock, flags);
	/* vpo_build rewrites the set that is not active: right after a switch the engine may still be fetching it.
	 * Wait for the switch to settle (two fields at most; bounded, in case the field interrupts have stopped) */
	for (i = 0; i < 10; i++) {
		spin_lock_irqsave(&v->lock, flags);
		settle = v->set_settle;
		spin_unlock_irqrestore(&v->lock, flags);
		if (!settle)
			break;
		ali_msleep_idle(10);
	}
	ret = vpo_build(v, &v->pend);
	spin_lock_irqsave(&v->lock, flags);
	v->geo_pending = ret ? was : true;
	spin_unlock_irqrestore(&v->lock, flags);
	return ret;
}

/* the same; a fixed window that does not suit the stream or output falls back to auto (v->mlock held) */
static int vpo_apply_fit(struct vpo *v)
{
	struct ali_vpo_config cfg = v->cfg;
	bool win_auto = v->win_auto, crop_on = v->crop_on;
	int ret = vpo_apply_config(v);

	if (ret && !v->win_auto) {
		v->win_auto = true;
		ret = vpo_apply_config(v);
		if (!ret)
			dev_warn(v->dev, "window %d %d %u %u does not fit %ux%u / a %ux%u picture: auto\n", v->win_x,
				 v->win_y, v->win_w, v->win_h, v->out.width, v->out.height, v->cfg.width, v->cfg.height);
	}
	if (ret && v->crop_on) {
		v->crop_on = false;
		ret = vpo_apply_config(v);
		if (!ret)
			dev_warn(v->dev, "crop %u %u %u %u does not fit a %ux%u picture: off\n", v->crop_x, v->crop_y,
				 v->crop_w, v->crop_h, v->cfg.width, v->cfg.height);
	}
	if (ret && v->cfg.crop_w) {		/* a strange one in the stream: rather all of the picture than none */
		v->cfg.crop_x = v->cfg.crop_y = v->cfg.crop_w = v->cfg.crop_h = 0;
		ret = vpo_apply_config(v);
	}
	if (ret) {				/* refused: the user's window and crop are not to blame */
		v->cfg = cfg;
		v->win_auto = win_auto;
		v->crop_on = crop_on;
	}
	return ret;
}

/* the alpha register value, lock held */
static u32 vpo_alpha_reg(const struct vpo *v)
{
	return v->alpha == 255 ? 0 : BIT(15) | v->alpha;
}

/* ---- interrupt side --------------------------------------------------------------------------------------- */
static void rel_push(struct vpo *v, u32 mask)
{
	unsigned int s;

	for (s = 0; mask; s++, mask >>= 1) {
		if (!(mask & 1))
			continue;
		if (v->rel_len == ARRAY_SIZE(v->rel)) {	/* a client that never reads: the oldest goes */
			v->rel_head = (v->rel_head + 1) % ARRAY_SIZE(v->rel);
			v->rel_len--;
		}
		v->rel[(v->rel_head + v->rel_len++) % ARRAY_SIZE(v->rel)] = s;
		v->busy &= ~BIT(s);
	}
	wake_up_interruptible(&v->wait);
}

static void write_geo(struct vpo *v, const struct vpo_geo *g)
{
	vp_wr(v, VP_YH_STEP, g->yh_step);
	vp_wr(v, VP_CH_STEP, g->ch_step);
	vp_wr(v, VP_YH_INIT, g->yh_init);
	vp_wr(v, VP_CH_INIT, g->ch_init);
	vp_wr(v, VP_Y_LAST, g->last);
	vp_wr(v, VP_C_LAST, g->last);
	vp_wr(v, 0x13C, 0);
	vp_wr(v, 0x140, 0);
	vp_wr(v, 0x144, 1);
	vp_wr(v, 0x148, 1);
	vp_wr(v, VP_CROP, g->crop);
	vp_wr(v, VP_CROP_END, g->crop_end);
	vp_wr(v, VP_MB, g->mb);
	vp_wr(v, VP_WIN_X, g->win_x);
	vp_wr(v, VP_WIN_Y, g->win_y);
	vp_wr(v, VP_BG, g->bg);
	vp_wr(v, VP_ALPHA, (vp_rd(v, VP_ALPHA) & ~0x80ff) | vpo_alpha_reg(v));
}

#define DEINT_AUTO	3
#define DEINT_AUTO_MAX_W 720	/* widest H.264 picture auto shows with MAF */

/* the deinterlacer in use: the sysfs choice, auto resolved for the stream */
static unsigned int vpo_deint(const struct vpo *v)
{
	unsigned int d = READ_ONCE(v->deint);

	if (d != DEINT_AUTO)
		return d;
	return v->cfg.codec == ALI_VPO_CODEC_H264 && v->cfg.width > DEINT_AUTO_MAX_W ? ALI_VPO_DEINT_BOB :
	       ALI_VPO_DEINT_MAF;
}

/* the fetch variant a picture needs on the current output */
static int pic_mode(struct vpo *v, const struct vpo_pic *p)
{
	if (p->flags & ALI_VPO_PROGRESSIVE || v->out.interlaced || vpo_deint(v) == ALI_VPO_DEINT_WEAVE)
		return 0;
	if (vpo_deint(v) == ALI_VPO_DEINT_MAF && p->maf && v->prev_valid)
		return 2;
	return 1;
}

/* give the held history picture back (the deinterlacer is off or the layer stops); lock held */
static void vpo_drop_prev(struct vpo *v)
{
	if (v->prev_valid && !(v->have_cur && v->cur.slot == v->prev_slot))
		v->retire_next |= BIT(v->prev_slot);
	v->prev_valid = false;
}

/* the clock (90 kHz) at this field interrupt; DMX: the demux STC, FREE: runs from the first SYNC picture shown */
static void vpo_clock(struct vpo *v, u64 now)
{
	u32 acc;
	u64 stc;

	if (v->clk.source == ALI_VPO_CLOCK_DMX) {
		v->stc_ok = !ali_dmx_read_stc(v->clk.dmx, &stc);
		if (v->stc_ok)
			v->stc = stc;
		return;
	}
	if (!v->clk_run) {
		v->stc_ok = false;
		return;
	}
	if (v->clk_hold) {
		v->clk_ns = now;
		v->clk_rem = 0;
		v->stc_ok = true;
		return;
	}
	/* ns -> ticks with the remainder kept: 9 / 100000 (32-bit, a stall is capped) */
	acc = (u32)min_t(u64, now - v->clk_ns, CLK_STALL_NS) * 9 + v->clk_rem;
	v->stc += acc / 100000;
	v->clk_rem = acc % 100000;
	v->clk_ns = now;
	v->stc_ok = true;
}

/* is the picture due: no clock or not SYNC = by its field count (true); else its pts is within half a field */
static bool vpo_due(const struct vpo *v, const struct vpo_pic *p)
{
	s64 diff;

	if (!(p->flags & ALI_VPO_SYNC) || !v->stc_ok)
		return true;
	/* pts + delay - stc, sign-extended from 33 bits */
	diff = (s64)((p->pts + v->delay - v->stc) << 31) >> 31;
	return diff <= (s64)(v->field_ticks / 2) || diff > SYNC_EARLY_MAX;
}

/* SYNC pictures that are late: the head goes while the one after it is due too (its slot is handed back) */
static void vpo_drop(struct vpo *v)
{
	while (v->stc_ok && v->qlen > 1) {
		const struct vpo_pic *h = &v->q[v->qhead], *n = &v->q[(v->qhead + 1) % QLEN];

		if (!(h->flags & n->flags & ALI_VPO_SYNC) || !vpo_due(v, h) || !vpo_due(v, n))
			break;
		if (!v->have_cur || v->cur.slot != h->slot)
			v->retire_next |= BIT(h->slot);
		v->dropped++;
		v->qhead = (v->qhead + 1) % QLEN;
		v->qlen--;
	}
}

/* one output field/frame is starting to be scanned out: choose what the next one shows (hold window) */
static void vpo_field(struct vpo *v, bool top, u64 now)
{
	struct vpo_geo *g = &v->geo;
	bool force = false, flip = false;
	int mode, gv;

	if (v->set_settle)
		v->set_settle--;
	/* slots replaced one field ago have been off screen since the last sync */
	if (v->retire)
		rel_push(v, v->retire);
	v->retire = v->retire_next;
	v->retire_next = 0;
	if (!v->enabled)
		return;

	vpo_clock(v, now);
	vp_rmw(v, VP_CTRL, 0, CTRL_HOLD);
	if (v->geo_pending) {
		v->geo = v->pend;
		if (v->active_set != g->set)
			v->set_settle = 2;	/* this field still fetches the old set, the next one the new set */
		v->active_set = g->set;
		v->geo_pending = false;
		v->geo_valid = true;
		write_geo(v, g);
		force = true;
	}
	if (v->have_cur && v->left)
		v->left--;
	if ((!v->have_cur || !v->left) && v->qlen && v->geo_valid) {
		const struct vpo_pic *n;
		bool ok;

		vpo_drop(v);
		n = &v->q[v->qhead];
		/* an interlaced picture starts with its first field: TFF after a top field interrupt is too early */
		ok = !v->out.interlaced || n->flags & ALI_VPO_PROGRESSIVE || !(n->flags & ALI_VPO_BFF) == !top;
		if (!vpo_due(v, n)) {
			/* SYNC picture early: the current one stays a field more */
			if (v->have_cur)
				v->repeated++;
		} else if (ok) {
			if (v->have_cur && v->cur.slot != n->slot) {
				if (vpo_deint(v) == ALI_VPO_DEINT_MAF) {
					/* the deinterlacer wants the previous picture while this one is shown */
					if (v->prev_valid && v->prev_slot != n->slot)
						v->retire_next |= BIT(v->prev_slot);
					v->prev_slot = v->cur.slot;
					v->prev_y = v->cur.y;
					v->prev_valid = true;
				} else {
					v->retire_next |= BIT(v->cur.slot);
				}
			}
			v->cur = *n;
			v->qhead = (v->qhead + 1) % QLEN;
			v->qlen--;
			v->have_cur = true;
			v->left = v->cur.fields;
			/*
			 * a progressive picture on a progressive output is timed by its pts alone: held for its two
			 * fields it would limit the output to half its rate (29.97 pictures on 50 Hz lost 5 a second)
			 */
			if (v->cur.flags & ALI_VPO_SYNC && v->cur.flags & ALI_VPO_PROGRESSIVE && v->stc_ok &&
			    !v->out.interlaced)
				v->left = 1;
			v->shown = 0;
			flip = true;
			if ((v->cur.flags & ALI_VPO_SYNC) && v->clk.source == ALI_VPO_CLOCK_FREE && !v->clk_run) {
				/* the free clock starts at the first SYNC picture shown */
				v->clk_run = true;
				v->stc = v->cur.pts & CLK_MASK;
				v->clk_ns = now;
				v->clk_rem = 0;
				v->stc_ok = true;
			}
		}
	}
	if (!flip && v->have_cur)
		v->shown++;
	if (!v->have_cur || !v->geo_valid)
		goto out;

	mode = pic_mode(v, &v->cur);
	gv = mode == 1;			/* the geometry variant: field fetch only for BOB; frame fetch for WEAVE and MAF */
	if (flip || force || mode != v->hw_var) {
		const struct vpo_var *vv = &g->var[gv];
		u32 fetch = mode == 1 ? 0 : mode == 2 ? 2 : 1;

		vp_wr(v, VP_MAF, mode == 2 ? v->cur.maf & 0x0fffffff : 0);
		vp_wr(v, VP_Y_TOP, v->cur.y & 0x0fffffff);
		vp_wr(v, VP_Y_BOT, v->cur.y & 0x0fffffff);
		vp_wr(v, VP_C_TOP, v->cur.c & 0x0fffffff);
		vp_wr(v, VP_C_BOT, v->cur.c & 0x0fffffff);
		vp_wr(v, VP_VC1, 0);
		if (mode == 2) {
			vp_wr(v, VP_PREV_Y, v->prev_y & 0x0fffffff);
			vp_wr(v, VP_PREV_Y2, v->prev_y & 0x0fffffff);
		}
		v->shown_pts = v->cur.pts;
		vp_wr(v, VP_YV_STEP, vv->ystep);
		vp_wr(v, VP_CV_STEP, vv->cstep);
		vp_rmw(v, VP_CTRL, CTRL_TILE | CTRL_B3 | CTRL_DIT | CTRL_VTAP2 | CTRL_CFMT | CTRL_DUPCOEF |
		       CTRL_FETCH | CTRL_PREV | CTRL_CSC | CTRL_CSC10,
		       g->tile | g->csc | fetch << 17 | (mode == 2 ? CTRL_DIT | CTRL_PREV : 0));
		vp_wr(v, VP_COEF, ali_pool_phys(ALI_DE_COEF(2 * g->set + gv)) & 0x0fffffff);
		v->hw_var = mode;
	}
	{
		/* bob: the next output frame shows field "shown" of the picture, first field first;
		 * MAF: the field the deinterlacer keeps, alternating per output frame as for bob (chosen on the TV against
		 * always the first field, 2026-12-16).  A picture kept past its fields (a pause, a stall, two in
		 * five of 50 fields on 60 Hz) stays on its last field: alternating the two fields of a still picture
		 * makes moving parts flicker, and the first one again would be a step back in time */
		bool bff = !!(v->cur.flags & ALI_VPO_BFF);
		unsigned int field = min_t(u32, v->shown, v->cur.fields - 1) & 1;
		bool bot = mode == 1 || mode == 2 ? field ^ bff : false;
		const u32 *ph = g->var[gv].ph[mode == 1 ? bot : 0];

		vp_wr(v, VP_YV_PH_T, ph[0]);
		vp_wr(v, VP_YV_PH_B, ph[1]);
		vp_wr(v, VP_CV_PH_T, ph[2]);
		vp_wr(v, VP_CV_PH_B, ph[3]);
		vp_rmw(v, VP_FIELD, 1, bot);
	}
	if (g->hidden || !v->visible)
		vp_rmw(v, VP_CTRL, CTRL_MP_ON, 0);
	else
		vp_rmw(v, VP_CTRL, 0, CTRL_MP_ON);
out:
	vp_rmw(v, VP_CTRL, CTRL_HOLD, 0);
}

static irqreturn_t vpo_irq(int irq, void *data)
{
	struct vpo *v = data;
	u32 r = readl(v->vou + VOU_ISR), en = r & 0x3f, st = (r >> 8) & 0x3f;
	bool missed;
	unsigned long flags;
	u64 now;

	if (!st)
		return IRQ_NONE;
	writel((r & ~0x3f00) | st << 8, v->vou + VOU_ISR);
	st &= en;
	if (!(st & (ISR_LM1 | ISR_LM2)))
		return IRQ_HANDLED;
	ali_display_vsync();
	spin_lock_irqsave(&v->lock, flags);
	/* both line matches: a field was missed; the parity guess below may be off once */
	missed = (st & (ISR_LM1 | ISR_LM2)) == (ISR_LM1 | ISR_LM2);
	now = ktime_get_ns();
	/* output field period from the interval between two fields (not across a missed one) */
	if (!missed && v->vsync_ns && now - v->vsync_ns >= 5000000 && now - v->vsync_ns <= 50000000)
		v->field_ticks = (u32)(now - v->vsync_ns) * 9 / 100000;
	v->vsyncs++;
	v->vsync_ns = now;
	vpo_field(v, !(st & ISR_LM2), now);
	spin_unlock_irqrestore(&v->lock, flags);
	return IRQ_HANDLED;
}

/* ---- process side ----------------------------------------------------------------------------------------- */
static void vpo_disable(struct vpo *v)
{
	unsigned long flags;

	spin_lock_irqsave(&v->lock, flags);
	v->enabled = false;
	vp_rmw(v, VP_CTRL, 0, CTRL_HOLD);
	vp_rmw(v, VP_CTRL, CTRL_MP_ON, 0);
	vp_rmw(v, VP_CTRL, CTRL_HOLD, 0);
	spin_unlock_irqrestore(&v->lock, flags);
	ali_msleep_idle(100);		/* > 2 fields of the slowest mode: the engine has let go of the slots */
	spin_lock_irqsave(&v->lock, flags);
	v->have_cur = false;
	v->prev_valid = false;
	v->hw_var = -1;
	v->retire = v->retire_next = 0;
	v->qlen = 0;
	v->clk_run = v->stc_ok = v->clk_hold = false;
	rel_push(v, v->busy);
	spin_unlock_irqrestore(&v->lock, flags);
	ali_pool_put(ALI_POOL_VPO);
}

/*
 * The motion map of the picture in frame slot "slot" for the deinterlacer: from the VE's flag map of that slot
 * (written by the engine while it decoded the picture) into the slot's map buffer in the DE area.  Process
 * context (SD ~100 instructions per macroblock).  Returns the buffer's physical address, 0 = not possible.
 */
static u32 vpo_build_maf(struct vpo *v, unsigned int slot)
{
	unsigned int cols = (v->cfg.width + 15) >> 4, rows = (v->cfg.height + 15) >> 4;
	const u32 *in;

	if (cols < 2 || cols > 128 || rows < 2 || rows > 72)
		return 0;
	in = ali_pool_virt(ALI_MAF_OFF + slot * ALI_MAF_FLAG_SIZE);
	dma_cache_inv((unsigned long)in, rows * 32);
	/* the firmware's choice: pictures up to 720x576 take the neighbourhood filter */
	if (v->cfg.width <= 720 && v->cfg.height <= 576)
		maf_map_sd(in, v->mafbuf, cols, rows);
	else
		maf_map_hd(in, v->mafbuf, cols, rows);
	__iowrite32_copy((void __iomem *)CKSEG1ADDR(ali_pool_phys(ALI_DE_MAF(slot))), v->mafbuf, rows * 8);
	return ali_pool_phys(ALI_DE_MAF(slot));
}

/* ali_pool_mutex held: the frame stores do not move between the look at their layout and the busy bit */
static int vpo_queue_locked(struct vpo *v, const struct ali_vpo_frame *f)
{
	const struct ali_pool_frames *st = &ali_pool_frames;
	unsigned long flags;
	struct vpo_pic p;
	u32 coff;
	int ret = 0;

	if (f->slot >= st->count || f->flags & ~(ALI_VPO_PROGRESSIVE | ALI_VPO_BFF | ALI_VPO_SYNC) || !v->cfg.width)
		return -EINVAL;
	coff = f->c_off ? f->c_off : st->luma;
	if (coff & 0x1ff || luma_size(&v->cfg) > st->luma || luma_size(&v->cfg) / 2 > st->stride ||
	    coff > st->stride - luma_size(&v->cfg) / 2)		/* no u32 wrap */
		return -EINVAL;
	p.slot = f->slot;
	p.y = ali_pool_phys(ALI_FRAMES_OFF + f->slot * st->stride);
	p.c = p.y + coff;
	p.flags = f->flags;
	p.fields = f->fields ? min_t(u32, f->fields, 1000) : 1;
	p.pts = f->pts;
	p.maf = 0;
	if (vpo_deint(v) == ALI_VPO_DEINT_MAF && !(f->flags & ALI_VPO_PROGRESSIVE) && !v->out.interlaced) {
		bool busy, same;

		spin_lock_irqsave(&v->lock, flags);
		busy = v->busy & BIT(f->slot);
		same = v->have_cur && v->cur.slot == f->slot && !v->qlen;
		p.maf = same ? v->cur.maf : 0;
		spin_unlock_irqrestore(&v->lock, flags);
		if (!busy && !p.maf)	/* a busy slot is refused below, and its map buffer may be in use */
			p.maf = vpo_build_maf(v, f->slot);
	}
	spin_lock_irqsave(&v->lock, flags);
	if (v->qlen == QLEN)
		ret = -EAGAIN;
	else if (v->busy & BIT(f->slot) && !(v->have_cur && v->cur.slot == f->slot && !v->qlen))
		ret = -EBUSY;		/* the same slot again is only fine right after itself (a repeat) */
	else {
		v->q[(v->qhead + v->qlen++) % QLEN] = p;
		v->busy |= BIT(f->slot);
	}
	spin_unlock_irqrestore(&v->lock, flags);
	return ret;
}

static int vpo_queue(struct vpo *v, const struct ali_vpo_frame *f)
{
	bool taken = ali_pool_get(ALI_POOL_VPO);	/* until vpo_disable() */
	int ret;

	mutex_lock(&ali_pool_mutex);
	ret = vpo_queue_locked(v, f);
	mutex_unlock(&ali_pool_mutex);
	if (ret && taken)
		ali_pool_put(ALI_POOL_VPO);	/* no picture of this stream was taken */
	return ret;
}

static long vpo_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct vpo *v = container_of(file->private_data, struct vpo, misc);
	void __user *up = (void __user *)arg;
	unsigned long flags;
	int ret = 0;

	switch (cmd) {
	case ALI_VPO_IOCCONFIG: {
		struct ali_vpo_config c;

		if (copy_from_user(&c, up, sizeof(c)))
			return -EFAULT;
		if (c.codec > ALI_VPO_CODEC_H264 || c.colorspace > ALI_VPO_CS_BT601_525 ||
		    c.dar > ALI_VPO_DAR_221_1)
			return -EINVAL;
		if (c.crop_w && (!c.crop_h || c.crop_x + c.crop_w > c.width || c.crop_y + c.crop_h > c.height))
			return -EINVAL;
		if (!c.crop_w)
			c.crop_x = c.crop_y = c.crop_h = 0;
		/* the window, alpha, layer order, background, aspect and deinterlacer are the sysfs attributes' */
		c.background = 0;
		c.aspect = 0;
		c.deint = 0;
		c.dst_x = c.dst_y = 0;
		c.dst_w = c.dst_h = 0;
		c.alpha = 0;
		c.order = 0;
		mutex_lock(&v->mlock);
		/* the pictures held stay on screen: the new size must not reach past their stores */
		mutex_lock(&ali_pool_mutex);
		ret = v->busy && luma_size(&c) > ali_pool_frames.luma ? -EBUSY : 0;
		mutex_unlock(&ali_pool_mutex);
		if (ret) {
			mutex_unlock(&v->mlock);
			return ret;
		}
		{
			struct ali_vpo_config old = v->cfg;

			v->cfg = c;
			ret = vpo_apply_fit(v);
			if (ret) {
				v->cfg = old;
			} else if (vpo_deint(v) != ALI_VPO_DEINT_MAF) {
				spin_lock_irqsave(&v->lock, flags);
				vpo_drop_prev(v);	/* no history needed any more */
				spin_unlock_irqrestore(&v->lock, flags);
			}
		}
		mutex_unlock(&v->mlock);
		return ret;
	}
	case ALI_VPO_IOCQUEUE: {
		struct ali_vpo_frame f;

		if (copy_from_user(&f, up, sizeof(f)))
			return -EFAULT;
		mutex_lock(&v->mlock);
		ret = vpo_queue(v, &f);
		mutex_unlock(&v->mlock);
		return ret;
	}
	case ALI_VPO_IOCENABLE: {
		u32 on;

		if (get_user(on, (u32 __user *)up))
			return -EFAULT;
		mutex_lock(&v->mlock);
		if (!on) {
			vpo_disable(v);
		} else {
			spin_lock_irqsave(&v->lock, flags);
			v->enabled = true;
			spin_unlock_irqrestore(&v->lock, flags);
		}
		mutex_unlock(&v->mlock);
		return 0;
	}
	case ALI_VPO_IOCFLUSH: {
		u32 mask = 0;

		spin_lock_irqsave(&v->lock, flags);
		while (v->qlen) {
			u32 s = v->q[v->qhead].slot;

			if (!(v->have_cur && v->cur.slot == s))
				mask |= BIT(s);
			v->qhead = (v->qhead + 1) % QLEN;
			v->qlen--;
		}
		v->clk_run = v->stc_ok = v->clk_hold = false;	/* the next SYNC picture restarts a free clock */
		rel_push(v, mask);
		spin_unlock_irqrestore(&v->lock, flags);
		return 0;
	}
	case ALI_VPO_IOCCLOCK: {
		struct ali_vpo_clock c;

		if (copy_from_user(&c, up, sizeof(c)))
			return -EFAULT;
		if (c.source > ALI_VPO_CLOCK_DMX || c.reserved)
			return -EINVAL;
		spin_lock_irqsave(&v->lock, flags);
		if (c.source != v->clk.source)
			v->clk_run = v->clk_hold = false;
		c.delay = 0;		/* the lip-sync delay is the sysfs attribute's */
		v->clk = c;
		spin_unlock_irqrestore(&v->lock, flags);
		return 0;
	}
	case ALI_VPO_IOCSTC: {
		struct ali_vpo_stc c;

		if (copy_from_user(&c, up, sizeof(c)))
			return -EFAULT;
		if (c.flags & ~ALI_VPO_STC_HOLD || c.reserved || c.stc < 0)
			return -EINVAL;
		spin_lock_irqsave(&v->lock, flags);
		if (v->clk.source != ALI_VPO_CLOCK_FREE) {
			spin_unlock_irqrestore(&v->lock, flags);
			return -EINVAL;
		}
		v->stc = (u64)c.stc & CLK_MASK;
		v->clk_ns = ktime_get_ns();
		v->clk_rem = 0;
		v->clk_run = v->stc_ok = true;
		v->clk_hold = c.flags & ALI_VPO_STC_HOLD;
		spin_unlock_irqrestore(&v->lock, flags);
		return 0;
	}
	case ALI_VPO_IOCSTATUS: {
		struct ali_vpo_status s;

		memset(&s, 0, sizeof(s));
		spin_lock_irqsave(&v->lock, flags);
		s.vsyncs = v->vsyncs;
		s.queued = v->qlen;
		s.shown = v->have_cur ? v->cur.slot : -1;
		s.width = v->out.width;
		s.height = v->out.height;
		s.interlaced = v->out.interlaced;
		s.shown_pts = v->shown_pts;
		s.vsync_ns = v->vsync_ns;
		s.dropped = v->dropped;
		s.repeated = v->repeated;
		s.stc = v->stc_ok ? (s64)(v->stc & CLK_MASK) : -1;
		spin_unlock_irqrestore(&v->lock, flags);
		return copy_to_user(up, &s, sizeof(s)) ? -EFAULT : 0;
	}
	}
	return -ENOTTY;
}

static ssize_t vpo_read(struct file *file, char __user *buf, size_t len, loff_t *ppos)
{
	struct vpo *v = container_of(file->private_data, struct vpo, misc);
	u32 out[ARRAY_SIZE(v->rel)];
	unsigned long flags;
	unsigned int n = 0;
	int ret;

	if (len < sizeof(u32))
		return -EINVAL;
	for (;;) {
		spin_lock_irqsave(&v->lock, flags);
		while (v->rel_len && n < ARRAY_SIZE(out) && (n + 1) * sizeof(u32) <= len) {
			out[n++] = v->rel[v->rel_head];
			v->rel_head = (v->rel_head + 1) % ARRAY_SIZE(v->rel);
			v->rel_len--;
		}
		spin_unlock_irqrestore(&v->lock, flags);
		if (n)
			break;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(v->wait, READ_ONCE(v->rel_len));
		if (ret)
			return ret;
	}
	return copy_to_user(buf, out, n * sizeof(u32)) ? -EFAULT : n * sizeof(u32);
}

static unsigned int vpo_poll(struct file *file, poll_table *wait)
{
	struct vpo *v = container_of(file->private_data, struct vpo, misc);

	poll_wait(file, &v->wait, wait);
	return READ_ONCE(v->rel_len) ? POLLIN | POLLRDNORM : 0;
}

static int vpo_open(struct inode *inode, struct file *file)
{
	struct vpo *v = container_of(file->private_data, struct vpo, misc);
	int ret = 0;

	mutex_lock(&v->mlock);
	if (v->opened)
		ret = -EBUSY;
	v->opened = true;
	if (!ret) {
		unsigned long flags;

		spin_lock_irqsave(&v->lock, flags);
		v->rel_len = 0;
		spin_unlock_irqrestore(&v->lock, flags);
	}
	mutex_unlock(&v->mlock);
	return ret;
}

static int vpo_release(struct inode *inode, struct file *file)
{
	struct vpo *v = container_of(file->private_data, struct vpo, misc);

	mutex_lock(&v->mlock);
	vpo_disable(v);
	{
		unsigned long flags;

		/* the clock is the stream's: the next client starts with a free clock (the sysfs delay stays) */
		spin_lock_irqsave(&v->lock, flags);
		memset(&v->clk, 0, sizeof(v->clk));
		v->clk.source = ALI_VPO_CLOCK_FREE;
		spin_unlock_irqrestore(&v->lock, flags);
	}
	v->opened = false;
	mutex_unlock(&v->mlock);
	return 0;
}

static const struct file_operations vpo_fops = {
	.owner = THIS_MODULE,
	.open = vpo_open,
	.release = vpo_release,
	.read = vpo_read,
	.poll = vpo_poll,
	.unlocked_ioctl = vpo_ioctl,
	.llseek = noop_llseek,
};

/* the output mode changed (ali-hdmi): new full-screen size, new scaler */
static int vpo_output(struct notifier_block *nb, unsigned long action, void *data)
{
	struct vpo *v = container_of(nb, struct vpo, nb);
	const struct ali_display_output *o = data;
	unsigned long flags;

	mutex_lock(&v->mlock);
	spin_lock_irqsave(&v->lock, flags);
	v->out = *o;
	v->hw_var = -1;
	spin_unlock_irqrestore(&v->lock, flags);
	if (!v->win_auto && (v->win_w > 4 * o->width || v->win_h > 4 * o->height))
		v->win_auto = true;		/* (checked again by vpo_build once a stream is configured) */
	if (v->cfg.width && vpo_apply_fit(v))
		dev_warn(v->dev, "the picture does not fit %ux%u, kept the old geometry\n", o->width, o->height);
	mutex_unlock(&v->mlock);
	return NOTIFY_OK;
}

/* ---- sysfs: the layer's enable / alpha / window, the shared layer order ----------------------------------- */
static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct vpo *v = dev_get_drvdata(dev);

	return sprintf(buf, "%d\n", READ_ONCE(v->visible));
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct vpo *v = dev_get_drvdata(dev);
	unsigned long flags;
	unsigned int on;

	if (kstrtouint(buf, 0, &on) || on > 1)
		return -EINVAL;
	spin_lock_irqsave(&v->lock, flags);
	v->visible = on;
	if (!on) {			/* off at the next sync; on: the field interrupt turns it on with a picture */
		vp_rmw(v, VP_CTRL, 0, CTRL_HOLD);
		vp_rmw(v, VP_CTRL, CTRL_MP_ON, 0);
		vp_rmw(v, VP_CTRL, CTRL_HOLD, 0);
	}
	spin_unlock_irqrestore(&v->lock, flags);
	return count;
}
static DEVICE_ATTR_RW(enable);

static ssize_t alpha_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct vpo *v = dev_get_drvdata(dev);

	return sprintf(buf, "%u\n", READ_ONCE(v->alpha));
}

static ssize_t alpha_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct vpo *v = dev_get_drvdata(dev);
	unsigned long flags;
	unsigned int a;

	if (kstrtouint(buf, 0, &a) || a > 255)
		return -EINVAL;
	spin_lock_irqsave(&v->lock, flags);
	v->alpha = a;
	vp_rmw(v, VP_CTRL, 0, CTRL_HOLD);
	vp_rmw(v, VP_ALPHA, 0x80ff, vpo_alpha_reg(v));
	vp_rmw(v, VP_CTRL, CTRL_HOLD, 0);
	spin_unlock_irqrestore(&v->lock, flags);
	return count;
}
static DEVICE_ATTR_RW(alpha);

static ssize_t window_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct vpo *v = dev_get_drvdata(dev);
	ssize_t n;

	mutex_lock(&v->mlock);
	if (v->win_auto)
		n = sprintf(buf, "0 0 %u %u (auto)\n", v->out.width, v->out.height);
	else
		n = sprintf(buf, "%d %d %u %u\n", v->win_x, v->win_y, v->win_w, v->win_h);
	mutex_unlock(&v->mlock);
	return n;
}

static ssize_t window_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct vpo *v = dev_get_drvdata(dev);
	bool old_auto;
	int x, y, old_x, old_y, ret = 0;
	unsigned int w, h, old_w, old_h;

	mutex_lock(&v->mlock);
	old_auto = v->win_auto;
	old_x = v->win_x;
	old_y = v->win_y;
	old_w = v->win_w;
	old_h = v->win_h;
	if (sysfs_streq(buf, "auto")) {
		v->win_auto = true;
	} else if (sscanf(buf, "%d %d %u %u", &x, &y, &w, &h) == 4 && w >= 16 && h >= 16 &&
		   w <= 4 * v->out.width && h <= 4 * v->out.height &&
		   x >= S16_MIN && x <= S16_MAX && y >= S16_MIN && y <= S16_MAX) {
		v->win_auto = false;
		v->win_x = x;
		v->win_y = y;
		v->win_w = w;
		v->win_h = h;
	} else {
		ret = -EINVAL;
	}
	/* the whole window in one geometry, taken by the interrupt at the next field */
	if (!ret && v->cfg.width)
		ret = vpo_apply_config(v);
	if (ret) {
		v->win_auto = old_auto;
		v->win_x = old_x;
		v->win_y = old_y;
		v->win_w = old_w;
		v->win_h = old_h;
	}
	mutex_unlock(&v->mlock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(window);

static ssize_t crop_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct vpo *v = dev_get_drvdata(dev);
	ssize_t n;

	mutex_lock(&v->mlock);
	if (v->crop_on)
		n = sprintf(buf, "%u %u %u %u\n", v->crop_x, v->crop_y, v->crop_w, v->crop_h);
	else
		n = sprintf(buf, "off\n");
	mutex_unlock(&v->mlock);
	return n;
}

static ssize_t crop_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct vpo *v = dev_get_drvdata(dev);
	bool old_on;
	unsigned int x, y, w, h, ox, oy, ow, oh;
	int ret = 0;

	mutex_lock(&v->mlock);
	old_on = v->crop_on;
	ox = v->crop_x;
	oy = v->crop_y;
	ow = v->crop_w;
	oh = v->crop_h;
	if (sysfs_streq(buf, "off")) {
		v->crop_on = false;
	} else if (sscanf(buf, "%u %u %u %u", &x, &y, &w, &h) == 4 && w >= 16 && h >= 16 && x < 8192 && y < 8192 &&
		   w <= 8192 && h <= 8192) {
		v->crop_on = true;
		v->crop_x = x;
		v->crop_y = y;
		v->crop_w = w;
		v->crop_h = h;
	} else {
		ret = -EINVAL;
	}
	if (!ret && v->cfg.width)
		ret = vpo_apply_config(v);	/* (a crop outside the picture is refused here: nothing changes) */
	if (ret) {
		v->crop_on = old_on;
		v->crop_x = ox;
		v->crop_y = oy;
		v->crop_w = ow;
		v->crop_h = oh;
	}
	mutex_unlock(&v->mlock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(crop);

static ssize_t background_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct vpo *v = dev_get_drvdata(dev);
	u32 bg;

	mutex_lock(&v->mlock);
	bg = v->bg;
	mutex_unlock(&v->mlock);
	return sprintf(buf, "0x%06x\n", bg);
}

static ssize_t background_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct vpo *v = dev_get_drvdata(dev);
	u32 bg, old;
	int ret = 0;

	if (kstrtou32(buf, 16, &bg) || bg > 0xffffff)
		return -EINVAL;
	mutex_lock(&v->mlock);
	old = v->bg;
	v->bg = bg;
	if (v->cfg.width)
		ret = vpo_apply_config(v);	/* only the register value changes: the filters are kept */
	if (ret)
		v->bg = old;
	mutex_unlock(&v->mlock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(background);

static const char *const aspect_names[] = { "stretch", "letterbox", "panscan" };

static ssize_t aspect_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct vpo *v = dev_get_drvdata(dev);
	u8 a;

	mutex_lock(&v->mlock);
	a = v->aspect;
	mutex_unlock(&v->mlock);
	return sprintf(buf, "%s\n", aspect_names[a]);
}

static ssize_t aspect_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct vpo *v = dev_get_drvdata(dev);
	u8 old;
	unsigned int i;
	int ret = 0;

	for (i = 0; i < ARRAY_SIZE(aspect_names); i++)
		if (sysfs_streq(buf, aspect_names[i]))
			break;
	if (i == ARRAY_SIZE(aspect_names))
		return -EINVAL;
	mutex_lock(&v->mlock);
	old = v->aspect;
	v->aspect = i;
	if (v->cfg.width)
		ret = vpo_apply_config(v);
	if (ret)
		v->aspect = old;
	mutex_unlock(&v->mlock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(aspect);

static const char *const deint_names[] = { "weave", "bob", "maf", "auto" };

static ssize_t deint_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct vpo *v = dev_get_drvdata(dev);

	return sprintf(buf, "%s\n", deint_names[READ_ONCE(v->deint)]);
}

static ssize_t deint_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct vpo *v = dev_get_drvdata(dev);
	unsigned long flags;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(deint_names); i++)
		if (sysfs_streq(buf, deint_names[i]))
			break;
	if (i == ARRAY_SIZE(deint_names))
		return -EINVAL;
	mutex_lock(&v->mlock);
	spin_lock_irqsave(&v->lock, flags);
	WRITE_ONCE(v->deint, i);
	if (vpo_deint(v) != ALI_VPO_DEINT_MAF)
		vpo_drop_prev(v);	/* no history needed any more */
	spin_unlock_irqrestore(&v->lock, flags);
	mutex_unlock(&v->mlock);
	return count;
}
static DEVICE_ATTR_RW(deint);

static ssize_t delay_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct vpo *v = dev_get_drvdata(dev);
	unsigned long flags;
	s32 d;

	spin_lock_irqsave(&v->lock, flags);
	d = v->delay;
	spin_unlock_irqrestore(&v->lock, flags);
	return sprintf(buf, "%d\n", d / 90);
}

static ssize_t delay_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	struct vpo *v = dev_get_drvdata(dev);
	unsigned long flags;
	int ms;

	if (kstrtoint(buf, 0, &ms) || ms < -CLK_DELAY_MAX / 90 || ms > CLK_DELAY_MAX / 90)
		return -EINVAL;
	spin_lock_irqsave(&v->lock, flags);
	v->delay = ms * 90;
	spin_unlock_irqrestore(&v->lock, flags);
	return count;
}
static DEVICE_ATTR_RW(delay);

static ssize_t layer_order_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sprintf(buf, "0x%04x\n", ali_display_get_layer_order());
}

static ssize_t layer_order_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned int v;
	int ret;

	if (kstrtouint(buf, 16, &v))
		return -EINVAL;
	ret = ali_display_set_layer_order(v);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(layer_order);

static struct attribute *vpo_attrs[] = {
	&dev_attr_enable.attr, &dev_attr_alpha.attr, &dev_attr_window.attr, &dev_attr_crop.attr,
	&dev_attr_background.attr, &dev_attr_aspect.attr, &dev_attr_deint.attr, &dev_attr_delay.attr,
	&dev_attr_layer_order.attr, NULL,
};
static const struct attribute_group vpo_group = { .attrs = vpo_attrs };

/* The part ali-hdmi's VPO init does not do: MP off, no deinterlacer, a valid filter block */
static void vpo_hw_init(struct vpo *v)
{
	unsigned long flags;
	u32 blk_phys = ali_pool_phys(ALI_DE_COEF(0));

	coef_block(&v->scratch, v->blk, 720, 720, 576, 576, 0x10000);
	__iowrite32_copy((void __iomem *)CKSEG1ADDR(blk_phys), v->blk, COEF_BLK / 4);
	spin_lock_irqsave(&v->lock, flags);
	vp_rmw(v, VP_CTRL, 0, CTRL_HOLD);
	vp_rmw(v, VP_CTRL, BIT(22) | CTRL_DIT | CTRL_PREV | CTRL_DUPCOEF | CTRL_MP_ON | CTRL_CSC | CTRL_CSC10, 0);
	vp_rmw(v, VP_ALPHA, 0x80ff, vpo_alpha_reg(v));
	vp_wr(v, VP_COEF, blk_phys & 0x0fffffff);
	vp_rmw(v, VP_CTRL, CTRL_HOLD, 0);
	v->active_set = 0;
	spin_unlock_irqrestore(&v->lock, flags);
}

static int vpo_probe(struct platform_device *pdev)
{
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	struct vpo *v;
	int ret;

	v = devm_kzalloc(&pdev->dev, sizeof(*v), GFP_KERNEL);
	if (!v || !res)
		return -ENOMEM;
	v->dev = &pdev->dev;
	v->vou = devm_ioremap(&pdev->dev, res->start, resource_size(res));
	v->dummy = devm_ioremap(&pdev->dev, 0x18000000, 4);
	v->irq = platform_get_irq(pdev, 0);
	if (!v->vou || !v->dummy)
		return -ENOMEM;
	if (v->irq < 0)
		return v->irq;
	mutex_init(&v->mlock);
	spin_lock_init(&v->lock);
	init_waitqueue_head(&v->wait);
	v->hw_var = -1;
	v->built_set = -1;
	v->field_ticks = FIELD_TICKS_DEF;
	v->cfg.background = 0x108080;
	v->win_auto = true;
	v->bg = 0x108080;
	v->aspect = ALI_VPO_ASPECT_STRETCH;
	v->deint = DEINT_AUTO;
	v->alpha = 255;
	v->visible = true;
	ali_display_get_output(&v->out);
	vpo_hw_init(v);
	ret = devm_request_irq(&pdev->dev, v->irq, vpo_irq, 0, "ali-vpo", v);
	if (ret)
		return ret;
	v->nb.notifier_call = vpo_output;
	ali_display_register_notifier(&v->nb);
	v->misc.minor = MISC_DYNAMIC_MINOR;
	v->misc.name = "alivpo";
	v->misc.fops = &vpo_fops;
	v->misc.parent = &pdev->dev;
	ret = misc_register(&v->misc);
	if (ret) {
		ali_display_unregister_notifier(&v->nb);
		return ret;
	}
	platform_set_drvdata(pdev, v);
	if (sysfs_create_group(&pdev->dev.kobj, &vpo_group))
		dev_warn(&pdev->dev, "cannot create the attributes\n");
	WRITE_ONCE(vpo_state, v);
	dev_info(&pdev->dev, "video layer, /dev/alivpo, IRQ %d, output %ux%u%c\n", v->irq,
		 v->out.width, v->out.height, v->out.interlaced ? 'i' : 'p');
	return 0;
}

static int vpo_remove(struct platform_device *pdev)
{
	struct vpo *v = platform_get_drvdata(pdev);

	WRITE_ONCE(vpo_state, NULL);
	sysfs_remove_group(&pdev->dev.kobj, &vpo_group);
	misc_deregister(&v->misc);
	ali_display_unregister_notifier(&v->nb);
	mutex_lock(&v->mlock);
	vpo_disable(v);
	mutex_unlock(&v->mlock);
	return 0;
}

static struct platform_driver vpo_driver = {
	.probe = vpo_probe,
	.remove = vpo_remove,
	.driver = {
		.name = "ali-vpo",
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(vpo_driver);

MODULE_DESCRIPTION("ALi C3503D video (main picture) layer");
MODULE_LICENSE("GPL");
