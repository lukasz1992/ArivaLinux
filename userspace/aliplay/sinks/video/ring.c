/*
 * ring.c: consumer of the VBV ring of /dev/alive (see ring.h and ALI_VE_IOCRING in ali-ve.h).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "ali-ve.h"
#include "ring.h"
#include "state.h"
#include "pages.h"


extern uint8_t *es;
extern size_t es_len;
extern int es_eof;

int es_ring, es_seg_closed;
volatile int ring_input_done;

static int ring_fd = -1;
static uint8_t *map_base;	/* the mmap of the rings (no-MMU: it also holds a reference on the /dev/alive file) */
static size_t map_len;
static volatile struct ali_ve_ring_ctl *ctl;
static volatile struct ali_ve_au *aus;
static struct ali_ve_ring info;

/* the AUs taken into the window (au_rd .. au_next), as they were when taken */
static struct mirror {
	uint32_t off, end, seg, flags;
	uint64_t pts;
	uint32_t sc_end;	/* SC ring index after its start codes */
} *mir;			/* info.au_count records, allocated by ring_attach() */
static size_t mir_size;

static uint32_t au_rd, au_next, seg;
static int seg_fresh = 1;	/* the next AU starts the segment wherever it is */
static uint32_t vbv_rd, sc_rd;

int ring_attach(int fd)
{
	size_t map;
	uint8_t *base;

	memset(&info, 0, sizeof(info));
	if (ioctl(fd, ALI_VE_IOCRING, &info) < 0) {
		perror("ALI_VE_IOCRING");
		return -1;
	}
	if (!info.au_count) {
		fprintf(stderr, "ring: no AU records\n");
		return -1;
	}
	map = info.sc_off + (size_t)info.sc_count * sizeof(struct ali_ve_sc);
	map = (map + 4095) & ~(size_t)4095;
	base = mmap(NULL, map, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (base == MAP_FAILED) {
		perror("mmap /dev/alive ring");
		return -1;
	}
	ring_detach();			/* (a ring of before: not mapped twice) */
	mir_size = info.au_count * sizeof(*mir);
	mir = pages_alloc(mir_size);
	if (!mir) {
		munmap(base, map);
		return -ENOMEM;
	}
	map_base = base;
	map_len = map;
	ring_fd = fd;
	ctl = (volatile struct ali_ve_ring_ctl *)(base + info.ctl_off);
	aus = (volatile struct ali_ve_au *)(base + info.au_off);
	es = base + info.vbv_off;
	es_len = 0;
	es_eof = 0;
	es_ring = 1;
	es_seg_closed = 0;
	seg_fresh = 1;
	au_rd = au_next = seg = vbv_rd = sc_rd = 0;
	printf("ring: VBV ring %u KiB, %u AU / %u SC records\n", info.vbv_size >> 10, info.au_count, info.sc_count);
	return 0;
}

uint32_t ring_size(void)
{
	return info.vbv_size;
}

void ring_records(uint32_t *au, uint32_t *sc)
{
	*au = info.au_count;
	*sc = info.sc_count;
}

uint32_t ring_free(void)
{
	uint32_t wr = ctl->vbv_wr, rd = ctl->vbv_rd;

	return (rd + info.vbv_size - wr - 1) % info.vbv_size;
}

static int commit(uint32_t off, uint32_t len, uint64_t pts, uint32_t flags)
{
	struct ali_ve_au a = { .offset = off, .len = len, .pts = pts, .dts = pts, .flags = flags };

	if (ioctl(ring_fd, ALI_VE_IOCCOMMIT, &a) < 0) {
		perror("ALI_VE_IOCCOMMIT");
		return -1;
	}
	return 0;
}

uint8_t *ring_reserve(size_t need, uint32_t *off)
{
	uint32_t size = info.vbv_size, guard = 256;

	if (need + guard > size / 2)
		return NULL;
	while (!stop_req && !video_done) {
		uint32_t wr = ctl->vbv_wr, rd = ctl->vbv_rd;
		uint32_t room = (rd + size - wr - 1) % size;
		uint32_t recs = (ctl->au_rd + info.au_count - ctl->au_wr - 1) % info.au_count;

		if (wr + need + guard <= size) {
			if (need <= room && recs) {
				feed_blocked = 0;
				*off = wr;
				return map_base + info.vbv_off + wr;
			}
		} else if (size - wr + need <= room && recs >= 2) {	/* it would cross the end: a PAD first */
			if (commit(wr, size - wr, 0, ALI_VE_AU_PAD))
				return NULL;
			continue;
		}
		feed_blocked = 1;	/* (the audio clock must not stay held for sound that cannot come: aclock.c) */
		usleep(5000);
	}
	feed_blocked = 0;
	return NULL;
}

int ring_publish(uint32_t off, size_t len, uint64_t pts)
{
	return commit(off, (uint32_t)len, pts, ALI_VE_AU_PTS);
}

/* take the published AUs into the window, up to the end of the segment; returns how many */
static int extend(void)
{
	int n = 0;

	while (!es_seg_closed && au_next != ctl->au_wr) {
		struct ali_ve_au a;
		struct mirror *m = &mir[au_next];

		memcpy(&a, (const void *)&aus[au_next], sizeof(a));
		if (a.flags & ALI_VE_AU_PAD) {
			es_seg_closed = 1;	/* the next data starts the next segment */
			*m = (struct mirror){ a.offset, a.offset + a.len, seg, a.flags, 0,
					      (a.sc_first + a.sc_count) % info.sc_count };
			au_next = (au_next + 1) % info.au_count;
			n++;
			break;
		}
		if (!seg_fresh && a.offset != es_len) {
			/* not where the last one ended (it should not happen): treat it like a new segment */
			fprintf(stderr, "ring: AU at %u, window ends at %zu: new segment\n", a.offset, es_len);
			es_seg_closed = 1;
			break;
		}
		if (seg_fresh) {
			es_len = a.offset;
			seg_fresh = 0;
		}
		if (a.flags & ALI_VE_AU_DISCONT) {
			static time_t told;		/* one line a second: they come in dozens, and the log is short */
			static unsigned int more;
			struct timespec t;

			clock_gettime(CLOCK_MONOTONIC, &t);
			more++;
			if (t.tv_sec != told) {
				fprintf(stderr, "ring: %u discontinuities (dropped PES %u, CC errors %u, overflows %u)\n",
					more, ctl->dropped_pes, ctl->cc_errors, ctl->overflows);
				told = t.tv_sec;
				more = 0;
			}
		}
		*m = (struct mirror){ a.offset, a.offset + a.len, seg, a.flags, a.pts,
				      (a.sc_first + a.sc_count) % info.sc_count };
		es_len = a.offset + a.len;
		au_next = (au_next + 1) % info.au_count;
		n++;
	}
	return n;
}

void ring_detach(void)
{
	pages_free(mir, mir_size);
	mir = NULL;
	if (map_base)
		munmap(map_base, map_len);
	map_base = NULL;
	map_len = 0;
	ring_fd = -1;
	ctl = NULL;
	aus = NULL;
	es_ring = 0;
	es = NULL;
	es_len = 0;
}

void ring_release(size_t keep)
{
	uint32_t nrd = vbv_rd, nsc = sc_rd, nau = au_rd;

	while (nau != au_next) {
		const struct mirror *m = &mir[nau];

		if (m->seg == seg && m->end > keep)
			break;
		nsc = m->sc_end;
		nau = (nau + 1) % info.au_count;
	}
	if (!seg_fresh)
		nrd = (uint32_t)keep % info.vbv_size;
	if (nau != au_rd || nrd != vbv_rd) {
		struct ali_ve_consume c = { nrd, nau, nsc, 0 };

		if (ioctl(ring_fd, ALI_VE_IOCCONSUME, &c) < 0) {
			fprintf(stderr, "ring: CONSUME vbv %u au %u sc %u: %s\n", nrd, nau, nsc, strerror(errno));
		} else {
			vbv_rd = nrd;
			au_rd = nau;
			sc_rd = nsc;
		}
	}
	extend();
}

int ring_wait(void)
{
	for (;;) {
		if (extend())
			return 0;
		if (es_seg_closed)
			return 0;
		if (stop_req) {
			es_eof = 1;			/* stopped: what the ring still holds is not decoded */
			return 0;
		}
		if (ring_input_done && au_next == ctl->au_wr) {
			usleep(20000);			/* the last AUs of the pump batch */
			if (extend())
				return 0;
			es_eof = 1;
			return 0;
		}
		usleep(4000);
	}
}

int ring_jump(size_t *at)
{
	if (!es_seg_closed)
		return 0;
	seg++;
	es_seg_closed = 0;
	seg_fresh = 1;
	ring_release(0);		/* everything of the old segment goes (its AUs have seg < seg now) */
	while (seg_fresh) {
		if (ring_wait() < 0)
			return -1;
		if (es_eof)
			return -1;
		if (es_seg_closed && seg_fresh) {	/* a PAD right after the PAD: skip it */
			seg++;
			es_seg_closed = 0;
		}
	}
	/* the window starts at the segment's first AU */
	*at = es_len;
	for (uint32_t i = au_rd; i != au_next; i = (i + 1) % info.au_count)
		if (mir[i].seg == seg && !(mir[i].flags & ALI_VE_AU_PAD)) {
			*at = mir[i].off;
			break;
		}
	ring_release(*at);
	return 0;
}

int ring_pts_au(size_t off, uint64_t *pts, uint64_t *id)
{
	for (uint32_t i = au_rd; i != au_next; i = (i + 1) % info.au_count) {
		const struct mirror *m = &mir[i];

		if (m->seg == seg && off >= m->off && off < m->end) {
			if (!(m->flags & ALI_VE_AU_PTS))
				return 0;
			*pts = m->pts;
			*id = (uint64_t)m->seg << 32 | m->off;
			return 1;
		}
	}
	return 0;
}

int ring_pts(size_t off, uint64_t *pts)
{
	uint64_t id;

	return ring_pts_au(off, pts, &id);
}
