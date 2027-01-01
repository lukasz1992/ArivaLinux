/* anim.c: values that move in time (layer positions, scroll offsets, palette bank levels).  Integer only. */
#include "gfx.h"

#define ANIMS 24
#define ONE 4096

static struct anim {
	int *val;		/* NULL with bank >= 0: a fade */
	int bank, from, to;
	uint32_t t0, ms;
	enum gfx_ease ease;
	int used;
} anims[ANIMS];
static int enabled = 1;

uint32_t gfx_now(void)
{
	return gfx_be_now();
}

void gfx_anim_enable(int on)
{
	enabled = on;
}

/* t in 0..ONE, cubic curves */
static int curve(enum gfx_ease e, int t)
{
	long long u = ONE - t;

	switch (e) {
	case GFX_OUT:
		return ONE - (int)(u * u * u / ((long long)ONE * ONE));
	case GFX_IN:
		return (int)((long long)t * t * t / ((long long)ONE * ONE));
	case GFX_IN_OUT:
		if (t < ONE / 2)
			return (int)(4LL * t * t * t / ((long long)ONE * ONE));
		return ONE - (int)(4 * u * u * u / ((long long)ONE * ONE));
	default:
		return t;
	}
}

static void apply(const struct anim *a, int v)
{
	if (a->val)
		*a->val = v;
	else
		gfx_fade(a->bank, v);
}

static void start(int *val, int bank, int from, int to, int ms, enum gfx_ease ease)
{
	struct anim *a = 0;
	int i;

	for (i = 0; i < ANIMS; i++)
		if (anims[i].used && anims[i].val == val && (val || anims[i].bank == bank))
			a = &anims[i];
	for (i = 0; i < ANIMS && !a; i++)
		if (!anims[i].used)
			a = &anims[i];
	if (!a || !enabled || ms <= 0 || from == to) {
		struct anim now = { .val = val, .bank = bank };

		if (a)
			a->used = 0;
		apply(&now, to);
		return;
	}
	*a = (struct anim){ val, bank, from, to, gfx_now(), (uint32_t)ms, ease, 1 };
	apply(a, from);
}

void gfx_anim(int *val, int to, int ms, enum gfx_ease ease)
{
	start(val, -1, *val, to, ms, ease);
}

void gfx_anim_fade(int bank, int from, int to, int ms)
{
	start(0, bank, from, to, ms, GFX_LINEAR);
}

int gfx_anim_step(void)
{
	uint32_t now = gfx_now();
	int i, running = 0;

	for (i = 0; i < ANIMS; i++) {
		struct anim *a = &anims[i];
		uint32_t dt = now - a->t0;

		if (!a->used)
			continue;
		if (dt >= a->ms) {
			apply(a, a->to);
			a->used = 0;
			continue;
		}
		apply(a, a->from + (int)((long long)(a->to - a->from) * curve(a->ease, (int)(dt * ONE / a->ms)) / ONE));
		running++;
	}
	return running;
}
