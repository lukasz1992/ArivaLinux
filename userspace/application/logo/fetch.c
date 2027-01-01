/* fetch.c: channel logos from the satellite stream -> DIR/<tsid>_<sid>.lg (format in lgenc.h): each file has the
 * 160x120 and the 80x60 picture, or the 80x60 alone when the flash limit leaves too little for the services not yet
 * stored.  The application has tuned already.  A run ends when every channel of the map with a picture has been seen
 * and one more picture of a seen channel comes (a full round).  It continues where the last one stopped: services with
 * both sizes on disk need no work.  The tests (test/main.c) feed a file through the same code. */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/dvb/dmx.h>
#include "mem.h"
#include "carousel.h"
#include "fetch.h"
#include "lgenc.h"
#include "map.h"
#include "png.h"
#include "ts.h"

#define MAXDIR 200
#define PAGE_KB 64		/* kernel buffer of the picture tap (the default is larger) */
#define RESERVE 700		/* bytes kept for each service of the map that has no file yet */
#define NOPIC "nopic.bin"	/* services without a picture in the last full round: 4 bytes each (tsid, sid; LE) */

static const char *dir;
static unsigned long limit;		/* bytes of flash: the sum of lg_cost() over the directory */
static unsigned long used;
static int round_done, checked;

/* what became of them, for the tests */
unsigned n_pes, n_pre, n_noname, n_unmapped, n_seen, n_written, n_small, n_same, n_have, n_over, n_bad, n_dup, n_io, n_empty;

#define fbuf (lf_block[1] + B_FILE)
#define c160 (lf_block[1] + B_LARGE)
#define c80 (lf_block[1] + B_SMALL)
_Static_assert(LG_FILE_MAX <= 24024, "B_FILE");

/* the channelId of "/channelFnImage/d/d/d/<id>.png" within the first 300 bytes of the PES */
static int pic_chan(const uint8_t *p, size_t n, uint32_t *id)
{
	static const char pre[] = "/channelFnImage/";
	size_t w = n < 300 ? n : 300, i;
	for (i = 0; i + sizeof pre - 1 <= w; i++) {
		size_t q = i + sizeof pre - 1, k;
		int ok = 1;
		if (memcmp(p + i, pre, sizeof pre - 1)) continue;
		for (k = 0; k < 3 && ok; k++) {
			if (q + 2 > w || !isdigit(p[q]) || p[q + 1] != '/') ok = 0;
			else q += 2;
		}
		if (ok) {
			uint32_t v = 0; size_t nd = 0;
			while (q < w && nd < 9 && isdigit(p[q])) { v = v * 10 + (p[q] - '0'); q++; nd++; }
			if (nd && q + 4 <= w && !memcmp(p + q, ".png", 4)) { *id = v; return 0; }
		}
	}
	return -1;
}

static long png_start(const uint8_t *p, size_t n)
{
	static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
	size_t i;
	for (i = 0; i + 8 <= n; i++) if (!memcmp(p + i, sig, 8)) return (long)i;
	return -1;
}

static void svc_name(unsigned tsid, unsigned sid, char *name, size_t cap, char *path, size_t pcap)
{
	snprintf(name, cap, "%u_%u.lg", tsid, sid);
	snprintf(path, pcap, "%s/%s", dir, name);
}

/* what is on disk for a service: 0 none, 1 80x60 only, 2 both sizes (a damaged file counts as none) */
static int disk_state(unsigned tsid, unsigned sid, unsigned long *size)
{
	char name[40], path[MAXDIR + 60];
	uint8_t h[4];
	struct stat st;
	int fd, st_ok = 0;
	svc_name(tsid, sid, name, sizeof name, path, sizeof path);
	if (stat(path, &st) || !S_ISREG(st.st_mode)) return 0;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return 0;
	if (read(fd, h, 4) == 4 && h[0] == 'L' && h[1] == 'G' && h[2] == 2 && (h[3] == 1 || h[3] == 2)) st_ok = h[3];
	close(fd);
	if (size) *size = (unsigned long)st.st_size;
	return st_ok;
}

/* the state of every map entry (entries of one service share it) */
static void refresh_states(void)
{
	int i, j;
	for (i = 0; i < map_n; i++) {
		map_tab[i].state = (uint8_t)disk_state(map_tab[i].tsid, map_tab[i].sid, NULL);
		for (j = 0; j < i; j++)
			if (map_tab[j].tsid == map_tab[i].tsid && map_tab[j].sid == map_tab[i].sid) { map_tab[i].state = map_tab[j].state; break; }
	}
}

static void set_service(unsigned tsid, unsigned sid, int field, int v)
{
	int i;
	for (i = 0; i < map_n; i++)
		if (map_tab[i].tsid == tsid && map_tab[i].sid == sid) {
			if (field == 0) map_tab[i].done = (uint8_t)v;
			else map_tab[i].state = (uint8_t)v;
		}
}

/* the same content already there? (read in pieces: no buffer) */
static int same_content(const char *path, const uint8_t *data, size_t len)
{
	uint8_t b[256];
	size_t done = 0;
	int fd = open(path, O_RDONLY | O_CLOEXEC), ok = fd >= 0;
	while (ok && done < len) {
		size_t want = len - done < sizeof b ? len - done : sizeof b;
		ssize_t r = read(fd, b, want);
		if (r != (ssize_t)want || memcmp(b, data + done, want)) ok = 0;
		else done += want;
	}
	if (fd >= 0) close(fd);
	return ok;
}

/* write data as the file of a service (tmp name, then rename): 0 written, 1 same content already there, -1 error */
static int write_file(const char *path, const char *tmp, const uint8_t *data, size_t len, unsigned long oldcost, unsigned long newcost)
{
	int fd; ssize_t w; struct stat st;
	if (stat(path, &st) == 0 && (size_t)st.st_size == len && same_content(path, data, len)) return 1;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return -1;
	w = write(fd, data, len);
	if (close(fd) || w != (ssize_t)len) { unlink(tmp); return -1; }
	if (rename(tmp, path)) { unlink(tmp); return -1; }
	used = used - oldcost + newcost;
	return 0;
}

/* distinct services of the map with no file, not known to lack a picture, not this one */
static unsigned unfiled(unsigned tsid, unsigned sid)
{
	int i, j; unsigned n = 0;
	for (i = 0; i < map_n; i++) {
		int first = 1;
		if (map_tab[i].state || map_tab[i].nopic) continue;
		if (map_tab[i].tsid == tsid && map_tab[i].sid == sid) continue;
		for (j = 0; j < i; j++)
			if (map_tab[j].tsid == map_tab[i].tsid && map_tab[j].sid == map_tab[i].sid) { first = 0; break; }
		if (first) n++;
	}
	return n;
}

static int svc_has_picture_seen(unsigned tsid, unsigned sid)
{
	int i;
	for (i = 0; i < map_n; i++)
		if (map_tab[i].tsid == tsid && map_tab[i].sid == sid && map_tab[i].seen) return 1;
	return 0;
}

/* the file of a service: the full picture when it fits with RESERVE for every service still without a file, else the
 * 80x60 one; never past the limit */
static void store(unsigned tsid, unsigned sid, int full_ok)
{
	char name[40], path[MAXDIR + 60], tmp[MAXDIR + 70];
	unsigned long nl, oldsz = 0, oldcost = 0, cf, cs, res;
	size_t lf = 0, ls = 0;
	int old = disk_state(tsid, sid, &oldsz), rc, want_full = 0;
	svc_name(tsid, sid, name, sizeof name, path, sizeof path);
	snprintf(tmp, sizeof tmp, "%s.part", path);
	nl = strlen(name);
	if (old) oldcost = lg_cost(oldsz, nl);
	res = unfiled(tsid, sid);
	if (full_ok && lg_build(c160, c80, 1, fbuf, &lf) == 0) {
		cf = lg_cost(lf, nl);
		if (used - oldcost + cf <= limit && limit - (used - oldcost + cf) >= RESERVE * res) want_full = 1;
	}
	if (want_full) {
		rc = write_file(path, tmp, fbuf, lf, oldcost, lg_cost(lf, nl));
		if (rc == 0 || rc == 1) { if (rc) n_same++; else n_written++; set_service(tsid, sid, 1, 2); }
		else n_io++;
		return;
	}
	if (lg_build(c160, c80, 0, fbuf, &ls)) { n_empty++; return; }
	cs = lg_cost(ls, nl);
	if (used - oldcost + cs > limit) { n_over++; return; }
	rc = write_file(path, tmp, fbuf, ls, oldcost, cs);
	if (rc == 0) { n_small++; set_service(tsid, sid, 1, 1); }
	else if (rc == 1) { n_same++; if (!old) set_service(tsid, sid, 1, 1); }
	else n_io++;
}

static void on_pes(const uint8_t *p, size_t n)
{
	uint32_t id; int k; long off; int plated[2];
	if (round_done) return;			/* the rest of the chunk after the round's end is not used */
	n_pes++;
	if (!map_ready) { n_pre++; return; }
	if (pic_chan(p, n, &id)) { n_noname++; return; }
	k = map_find(id);
	if (k < 0) { n_unmapped++; return; }
	if (map_tab[k].seen) { round_done = 1; return; }	/* a second picture of this channel: the round is complete */
	map_tab[k].seen = 1;
	n_seen++;
	if (map_tab[k].done) { n_dup++; return; }		/* another channelId of the same service is stored */
	if (map_tab[k].state == 2) { n_have++; set_service(map_tab[k].tsid, map_tab[k].sid, 0, 1); return; }
	off = png_start(p, n);
	if (off < 0 || png_logo(p + off, n - (size_t)off, c160, c80)) { n_bad++; return; }
	if (lg_prepare(c160, c80, plated)) { n_empty++; return; }
	store(map_tab[k].tsid, map_tab[k].sid, 1);
	set_service(map_tab[k].tsid, map_tab[k].sid, 0, 1);
}

static void on_sec(const uint8_t *s, size_t n)
{
	carousel_section(s, n);
}

/* the directory's regular files are the budget already in use (the nopic file too); stray .part files are removed, and
 * the logos of services that are no longer wanted: their place is for the others */
static int dir_scan(void)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	if (!d) return -1;
	while ((e = readdir(d))) {
		size_t l = strlen(e->d_name);
		char path[MAXDIR + 280];
		struct stat st;
		unsigned tsid, sid;
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		if (map_wants && sscanf(e->d_name, "%u_%u.lg", &tsid, &sid) == 2 && !map_wants(tsid, sid)) { unlink(path); continue; }
		if (l > 5 && !strcmp(e->d_name + l - 5, ".part")) { unlink(path); continue; }
		if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) used += lg_cost((unsigned long)st.st_size, l);
	}
	closedir(d);
	return 0;
}

/* the services without a picture: read from NOPIC; after a complete round they are written again */
static void load_nopic(void)
{
	char path[MAXDIR + 60];
	uint8_t b[4]; int fd, i;
	snprintf(path, sizeof path, "%s/%s", dir, NOPIC);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return;
	while (read(fd, b, 4) == 4) {
		unsigned tsid = b[0] | b[1] << 8, sid = b[2] | b[3] << 8;
		for (i = 0; i < map_n; i++)
			if (map_tab[i].tsid == tsid && map_tab[i].sid == sid) map_tab[i].nopic = 1;
	}
	close(fd);
}

/* after a complete round: the services none of whose channels came in the round */
static void save_nopic(void)
{
	uint8_t buf[4 * MAP_MAX]; size_t n = 0; int i;
	char path[MAXDIR + 60], tmp[MAXDIR + 70];
	unsigned long oldsz = 0, oldcost = 0, newcost;
	struct stat st;
	for (i = 0; i < map_n; i++) {
		int j, first = 1;
		if (svc_has_picture_seen(map_tab[i].tsid, map_tab[i].sid)) continue;
		for (j = 0; j < i; j++)
			if (map_tab[j].tsid == map_tab[i].tsid && map_tab[j].sid == map_tab[i].sid) { first = 0; break; }
		if (!first) continue;
		buf[n++] = (uint8_t)map_tab[i].tsid; buf[n++] = (uint8_t)(map_tab[i].tsid >> 8);
		buf[n++] = (uint8_t)map_tab[i].sid; buf[n++] = (uint8_t)(map_tab[i].sid >> 8);
	}
	snprintf(path, sizeof path, "%s/%s", dir, NOPIC);
	snprintf(tmp, sizeof tmp, "%s.part", path);
	if (stat(path, &st) == 0) { oldsz = (unsigned long)st.st_size; oldcost = lg_cost(oldsz, strlen(NOPIC)); }
	newcost = lg_cost(n, strlen(NOPIC));
	if (used - oldcost + newcost > limit) return;
	write_file(path, tmp, buf, n, oldcost, newcost);
	for (i = 0; i < map_n; i++) map_tab[i].nopic = (uint8_t)(!svc_has_picture_seen(map_tab[i].tsid, map_tab[i].sid));
}

static int open_pics(void)
{
	struct dmx_pes_filter_params f;
	int fd = open("/dev/dvb/adapter0/demux0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return -1;
	ioctl(fd, DMX_SET_BUFFER_SIZE, PAGE_KB << 10);		/* a failure leaves the default */
	memset(&f, 0, sizeof f);
	f.pid = (uint16_t)ts_pid_pics;
	f.input = DMX_IN_FRONTEND;
	f.output = DMX_OUT_TSDEMUX_TAP;
	f.pes_type = DMX_PES_OTHER;
	f.flags = DMX_IMMEDIATE_START;
	if (ioctl(fd, DMX_SET_PES_FILTER, &f) < 0) { close(fd); return -1; }
	return fd;
}

static int open_sections(void)
{
	struct dmx_sct_filter_params f;
	int fd = open("/dev/dvb/adapter0/demux0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return -1;
	memset(&f, 0, sizeof f);
	f.pid = (uint16_t)ts_pid_sec;
	f.filter.mask[0] = 0;			/* every table: DII 0x3B and DDB 0x3C are told apart in carousel.c */
	f.flags = DMX_IMMEDIATE_START | DMX_CHECK_CRC;
	if (ioctl(fd, DMX_SET_FILTER, &f) < 0) { close(fd); return -1; }
	return fd;
}

/* the services with a picture (any channel of them seen) that have no file */
static unsigned missing_count(void)
{
	int i, j; unsigned n = 0;
	for (i = 0; i < map_n; i++) {
		int first = 1;
		if (!svc_has_picture_seen(map_tab[i].tsid, map_tab[i].sid)) continue;
		for (j = 0; j < i; j++)
			if (map_tab[j].tsid == map_tab[i].tsid && map_tab[j].sid == map_tab[i].sid) { first = 0; break; }
		if (first && !map_tab[i].state) n++;
	}
	return n;
}

/* a run that finds everything on disk already: the services not marked nopic all have both sizes */
static int nothing_to_do(void)
{
	int i;
	for (i = 0; i < map_n; i++)
		if (!map_tab[i].nopic && map_tab[i].state != 2) return 0;
	return map_n > 0;
}

int lf_begin(const char *to, unsigned long most)
{
	dir = to;
	limit = most;
	used = 0;
	round_done = checked = 0;
	if ((mkdir(dir, 0755) && errno != EEXIST) || dir_scan())
		return -1;
	map_clear();
	carousel_reset();
	ts_init(on_pes, on_sec);
	return 0;
}

int lf_state(void)
{
	if (round_done)
		return LF_ROUND;
	if (map_ready && !checked) {
		checked = 1;
		refresh_states();
		load_nopic();
		if (nothing_to_do())
			return LF_NOTHING;
	}
	return LF_MORE;
}

int lf_end(int state)
{
	if (state == LF_NOTHING)
		return 0;
	if (!round_done)
		return -1;
	save_nopic();
	return (int)missing_count();
}

unsigned long lf_used(void) { return used; }

int lf_run(const char *to, unsigned long most, int seconds, const volatile int *stop)
{
	uint8_t buf[TS_SEC_MAX];
	time_t from = time(NULL);
	int state = LF_MORE, rc = -1;
	struct pollfd pf[2] = { { -1, POLLIN, 0 }, { -1, POLLIN, 0 } };

	if (lf_begin(to, most))
		return -1;
	pf[0].fd = open_pics();
	pf[1].fd = open_sections();
	if (pf[0].fd >= 0 && pf[1].fd >= 0) {
		while (!*stop && time(NULL) - from < seconds && (state = lf_state()) == LF_MORE) {
			ssize_t n;

			if (map_ready && pf[1].fd >= 0) {	/* the table is read: the carousel is no longer needed */
				close(pf[1].fd);
				pf[1].fd = -1;		/* poll() passes over it */
			}
			if (poll(pf, 2, 200) <= 0)
				continue;
			if (pf[0].revents & POLLIN && (n = read(pf[0].fd, buf, sizeof buf / 188 * 188)) > 0)
				ts_push(buf, (size_t)n);
			if (pf[1].revents & POLLIN && (n = read(pf[1].fd, buf, sizeof buf)) > 0)
				ts_section_direct(buf, (size_t)n);
		}
		rc = lf_end(state);
	}
	if (pf[0].fd >= 0)
		close(pf[0].fd);
	if (pf[1].fd >= 0)
		close(pf[1].fd);
	return rc;
}
