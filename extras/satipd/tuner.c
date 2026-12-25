/*
 * tuner.c - the one tuner: tune cache, pid reference counts over all streams (a demux filter per PID
 * exists once no matter how many clients want it), stats cache refreshed once a second.
 */
#include <string.h>
#include "satipd.h"

const struct be_ops *be;			/* chosen by main.c before tuner_init() */

static int tuned;
static struct tune_req cur;
static int pidref[PID_COUNT];
static int nfilters;
static struct be_stats st_cache;
static int st_valid;

static int same_req(const struct tune_req *a, const struct tune_req *b)
{
	return a->rf_khz == b->rf_khz && a->pol_h == b->pol_h && a->sys == b->sys &&
	       a->sr_ksps == b->sr_ksps && a->mtype == b->mtype && a->fec == b->fec &&
	       a->ro == b->ro && a->plts == b->plts && a->src == b->src;
}

int tuner_init(void)
{
	int fd = -1;

	if (!be)
		return -1;
	if (be->open(&fd) < 0)
		return -1;
	LOGI("backend %s: adapter %d", be->name, cfg.adapter);
	return fd;
}

int tuner_tune(const struct tune_req *r)
{
	if (tuned && same_req(&cur, r))
		return 0;				/* already there: nothing to do */
	if (be->tune(r) < 0) {
		tuned = 0;
		return -1;
	}
	if (tuned)
		rx_flush();				/* nothing of the old transponder goes out */
	cur = *r;
	tuned = 1;
	st_valid = 0;
	return 0;
}

int tuner_is_tuned(void)
{
	return tuned;
}

const struct tune_req *tuner_cur(void)
{
	return &cur;
}

void tuner_refresh_stats(void)
{
	if (tuned && be->stats(&st_cache) == 0)
		st_valid = 1;
	else
		st_valid = 0;
}

int tuner_stats(struct be_stats *s)
{
	memset(s, 0, sizeof(*s));
	if (!tuned)
		return -1;
	if (!st_valid)
		tuner_refresh_stats();
	if (!st_valid)
		return -1;
	*s = st_cache;
	return 0;
}

/* a stream takes (on=1) or gives back (on=0) one PID; the demux filter is shared */
int tuner_pid_ref(unsigned pid, int on)
{
	if (pid >= PID_COUNT)
		return -1;
	if (on) {
		if (pidref[pid]++ == 0) {
			if (be->pid_set(pid, 1) < 0) {
				pidref[pid]--;
				return -1;
			}
			nfilters++;
		}
	} else if (pidref[pid] > 0 && --pidref[pid] == 0) {
		be->pid_set(pid, 0);
		nfilters--;
	}
	return 0;
}

int tuner_pid_count(void)
{
	return nfilters;
}

/* no client left: every filter off, LNB voltage/tone off (be->release), state forgotten */
void tuner_release(void)
{
	memset(pidref, 0, sizeof(pidref));
	nfilters = 0;
	if (be)
		be->release();
	tuned = 0;
	st_valid = 0;
}
