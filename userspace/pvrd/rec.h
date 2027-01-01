/* rec.h: the recording engine (rec.c).  One recording at a time; the control code (pvrd.c) calls these from the main
 * thread, the reader and writer threads run inside.  Limits: REC_* below. */
#ifndef PVRD_REC_H
#define PVRD_REC_H

#include <stddef.h>
#include <stdint.h>
#include "ctl.h"

#define REC_PIDS_USER		12	/* PIDs in one "record" request (PAT, PMTs and PCR are added on top) */
#define REC_PIDS_MAX		16	/* demux filters of one recording (each is an open demux0 fd; the driver has 24) */
#define REC_CACHE_MIN_KB	256
#define REC_CACHE_MAX_KB	8192
#define REC_CACHE_DEF_KB	6144

enum rec_reason { REC_STOP_USER = 1, REC_STOP_LIMIT, REC_STOP_EOF, REC_STOP_ERROR };

struct rec_req {
	const char *file;
	uint16_t pids[REC_PIDS_USER];
	unsigned npids;
	uint16_t pmt;			/* pmt=PID, 0: none */
	unsigned cache_kb;		/* 0: the default */
	uint64_t limit_bytes;		/* 0: none */
	unsigned limit_sec;		/* 0: none */
};

struct rec_sum {			/* the last recording, valid after rec_tick() returned 1 */
	char file[200];
	uint64_t bytes, drops, cc_errors;
	unsigned sec;
	int reason;			/* enum rec_reason */
	int err;			/* errno of the failed write or read, 0: none */
};

void rec_set_test(const char *src, unsigned rate_kbps);	/* -T FILE, -R KBPS: the test source instead of dvr0 */
#ifdef PVRD_TEST
void rec_set_disk(unsigned kbps);			/* -D KBPS: a slow disk (test builds only) */
#endif

void rec_reserve(void);
int rec_start(const struct rec_req *rq, char *err, size_t errlen);
int rec_running(void);
int rec_stopping(void);
int rec_request_stop(int reason);
int rec_add_pid(unsigned pid, char *err, size_t errlen);
int rec_del_pid(unsigned pid, char *err, size_t errlen);
int rec_tick(void);				/* 1 when a recording has just finished (rec_last() has it) */
void rec_second(void);				/* once a second: memory limit, rates, time limit */
void rec_status(struct ctl_client *k);
const struct rec_sum *rec_last(void);
const char *rec_reason_name(int reason);	/* stop, limit, eof, error */

#endif
