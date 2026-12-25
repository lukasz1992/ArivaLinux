/* job.h - the worker thread: one slow command at a time (mount, unmount, remount, benchmark, sleep, wake).
 * The main loop submits a job, the worker runs it and writes one byte to the notify pipe; the main loop then takes
 * the finished job (job_take) and sends its line to the client.  Only one job is queued or running: a second
 * submit fails with -1 (the client gets "err busy").  The hand-off is a pipe (a byte per job), not a mutex.
 */
#ifndef DISKD_JOB_H
#define DISKD_JOB_H

#include "probe.h"

enum job_kind { JOB_NONE, JOB_MOUNT, JOB_UNMOUNT, JOB_BENCH, JOB_SLEEP, JOB_WAKE, JOB_REMOUNT_RW, JOB_REMOUNT_RO,
		JOB_UPGRADE };

#define UPGRADE_FILE	"ALiLinux.abs"	/* autoupgrade: this file in the root of a mounted stick */
#define FORCE_FILE	"FORCE.000"	/* next to UPGRADE_FILE: the upgrade erases the settings; alone: nothing */
#ifndef ALIUPDATE
#define ALIUPDATE	"/bin/aliupdate"
#endif

struct job {
	enum job_kind kind;
	unsigned int serial;		/* the requesting client (0: none, e.g. automount) */
	char dev[NAME_MAX_D];		/* device name ("" when the argument is a mountpoint) */
	char mp[PATH_MAX_D];		/* mount: the mountpoint asked for; unmount, benchmark, remount: the argument */
	int have_mp;
	int ro, force;			/* mount: read-only (the default); unmount: force */
	int made;			/* unmount: the mountpoint was made by mount (removed after the unmount) */
	int probe;			/* automount=0: mounted only to look for UPGRADE_FILE (unmounted after) */

	/* results, written by the worker */
	int ok;
	char line[320];			/* the final reply line, without the newline: "ok ..." or "err ..." */
	char evdev[NAME_MAX_D];		/* the event's device (mount, unmount, remount) */
	char evmp[PATH_MAX_D];		/* the event's mountpoint */
	char evfs[12];			/* mount: file system */
	int evro;			/* mount, remount: read-only */
	int made_dir;			/* mount: the mountpoint directory was made here */
	int reboot;			/* upgrade: written, the file deleted; aliupdate restarts the box */
};

/* notify_fd: written (one byte) when a job is finished; testmode: a -R tree, no mount(2) / SG_IO */
void job_init(int notify_fd, int testmode);
int job_start(void);			/* the worker thread: 0, or -1 */
int job_submit(const struct job *j);	/* 0 queued, -1 busy */
int job_take(struct job *out);		/* 1: a finished job was copied out; 0: none */

#endif
