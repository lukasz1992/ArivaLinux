/*
 * fe_file.c: the PC's "tuner".  APP_TS names a directory of transport stream files called like *_10719v*.ts
 * (frequency in MHz and polarisation); tuning to such a transponder "locks", and the filters read the file.
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dvb.h"

static char file[768];

int dvb_tune(const struct tp *tp, int port)
{
	const char *dir = getenv("APP_TS");
	struct dirent *e;
	char want[24];
	DIR *d;
	int k;

	(void)port;
	file[0] = 0;
	d = dir ? opendir(dir) : NULL;
	while (d && !file[0] && (e = readdir(d)))
		for (k = -2; k <= 2 && !file[0]; k++) {	/* the name has the frequency to the MHz */
			snprintf(want, sizeof(want), "_%u%c", tp->khz / 1000 + k, tp->pol_h ? 'h' : 'v');
			if (strstr(e->d_name, want) && strstr(e->d_name, ".ts") && !strstr(e->d_name, "nonull"))
				snprintf(file, sizeof(file), "%s/%s", dir, e->d_name);
		}
	if (d)
		closedir(d);
	return file[0] ? 0 : -1;		/* no file: no need to wait for a lock */
}

int net_tuner(void) { return 0; }
void net_tuner_set(uint32_t ip, uint16_t port) { (void)ip, (void)port; }
void net_tuner_pids(const uint16_t *pid, int n) { (void)pid, (void)n; }
void net_tuner_stop(void) { }

void dvb_switch_again(void)
{
}

int dvb_status(struct dvb_signal *st)
{
	memset(st, 0, sizeof(*st));
	if (file[0])
		*st = (struct dvb_signal){ 1, 720, 640, -420, 114, 0, 0 };
	st->lock_only = getenv("APP_NETTUNER") != NULL;	/* as with a virtual tuner */
	return 0;
}

void dvb_power_off(void)
{
	file[0] = 0;
}

struct dvb_filter {
	FILE *f;
	uint16_t pid;
	uint8_t table, mask;
	int len, packets;
	uint8_t acc[DVB_SECTION_MAX + 188];
	struct pes_cut cut;
	int pes_on;
};

struct dvb_filter *dvb_filter_open(uint16_t pid, uint8_t table, uint8_t mask)
{
	struct dvb_filter *x = file[0] ? calloc(1, sizeof(*x)) : NULL;

	if (!x)
		return NULL;
	x->f = fopen(file, "rb");
	x->pid = pid;
	x->table = table;
	x->mask = mask;
	if (!x->f) {
		free(x);
		return NULL;
	}
	return x;
}

static uint32_t crc32_mpeg(const uint8_t *p, int n)
{
	uint32_t c = 0xFFFFFFFF;
	int i;

	while (n--) {
		c ^= (uint32_t)*p++ << 24;
		for (i = 0; i < 8; i++)
			c = c & 0x80000000 ? c << 1 ^ 0x04C11DB7 : c << 1;
	}
	return c;
}

/* a whole matching section from the start of the accumulator, if there is one */
static int take(struct dvb_filter *f, uint8_t *buf)
{
	while (f->len >= 3 && f->acc[0] != 0xFF) {
		int n = 3 + (((f->acc[1] & 0x0F) << 8) | f->acc[2]), good;

		if (n > DVB_SECTION_MAX)
			break;
		if (f->len < n)
			return 0;
		good = (f->acc[0] & f->mask) == (f->table & f->mask) && (!(f->acc[1] & 0x80) || !crc32_mpeg(f->acc, n));
		if (good)
			memcpy(buf, f->acc, n);
		f->len -= n;
		memmove(f->acc, f->acc + n, f->len);
		if (good)
			return n;
	}
	f->len = 0;
	return 0;
}

int dvb_filter_read(struct dvb_filter *f, uint8_t *buf)
{
	uint8_t pkt[188];
	int n, budget = 20000;

	if (!f)
		return 0;
	if (f->len && (n = take(f, buf)))
		return n;
	while (budget--) {
		const uint8_t *p = pkt + 4, *end = pkt + 188;

		if (fread(pkt, 1, 188, f->f) != 188) {
			rewind(f->f);
			f->len = 0;
			return 0;
		}
		if (pkt[0] != 0x47 || (((pkt[1] & 0x1F) << 8) | pkt[2]) != f->pid || !(pkt[3] & 0x10))
			continue;
		if (pkt[3] & 0x20)
			p += 1 + p[0];
		if (p >= end)
			continue;
		if (pkt[1] & 0x40) {
			int ptr = *p++;

			if (p + ptr > end)
				continue;
			if (f->len && f->len + ptr <= (int)sizeof(f->acc)) {	/* the end of the section before */
				memcpy(f->acc + f->len, p, ptr);
				f->len += ptr;
				n = take(f, buf);
			} else {
				n = 0;
			}
			f->len = end - (p + ptr);
			memcpy(f->acc, p + ptr, f->len);
			if (n)
				return n;
		} else if (f->len && f->len + (end - p) <= (int)sizeof(f->acc)) {
			memcpy(f->acc + f->len, p, end - p);
			f->len += end - p;
		} else {
			continue;
		}
		if ((n = take(f, buf)))
			return n;
	}
	return 0;
}

void dvb_filter_buffer(struct dvb_filter *f, int size)
{
}

int dvb_stc(struct dvb_filter *f, uint64_t *stc)
{
	return -1;
}

struct dvb_filter *dvb_pes_open(uint16_t pid)
{
	struct dvb_filter *x = dvb_filter_open(pid, 0, 0);

	if (x)
		x->cut.buf = malloc(PES_MAX);
	return x;
}

/* a few packets at each call: a file has no clock of its own */
int dvb_pes_read(struct dvb_filter *f, const uint8_t **pes)
{
	uint8_t pkt[188];
	int len, budget = 400;

	if (!f || !f->cut.buf)
		return 0;
	while (!(len = pes_next(&f->cut, pes)) && budget--) {
		const uint8_t *p = pkt + 4;

		if (fread(pkt, 1, 188, f->f) != 188) {
			rewind(f->f);
			f->cut.len = f->cut.done = f->pes_on = 0;
			return 0;
		}
		if (pkt[0] != 0x47 || (((pkt[1] & 0x1F) << 8) | pkt[2]) != f->pid || !(pkt[3] & 0x10))
			continue;
		if (pkt[3] & 0x20)
			p += 1 + p[0];
		if (pkt[1] & 0x40)
			f->pes_on = 1;
		if (f->pes_on && p < pkt + 188) {
			if (pes_room(&f->cut) < 188)
				f->cut.len = f->cut.done = 0;
			pes_put(&f->cut, p, pkt + 188 - p);
		}
	}
	return len;
}

void dvb_filter_close(struct dvb_filter *f)
{
	if (f) {
		fclose(f->f);
		free(f->cut.buf);
		free(f);
	}
}

void dvb_reserve(void)
{
}
