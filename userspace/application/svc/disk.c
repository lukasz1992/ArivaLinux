/* disk.c: diskd mounts read-only; a recording asks for the disk to be made writable first.  These requests are waited
 * for (they take a moment, on the user's order).  The PC build records into APP_DISK. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "disk.h"
#include "sock.h"

#define DIR_NAME "Recordings"

int disk_matches(const char *name, const char *label, const char *dev)
{
	char both[64];

	snprintf(both, sizeof(both), "%s (%s)", label, dev);
	if (!strcmp(name, both) || !strcmp(name, dev))
		return 2;
	/* its place may have changed: by the name alone */
	return label[0] && (!strcmp(name, label) || (!strncmp(name, label, strlen(label)) && !strncmp(name + strlen(label), " (sd", 4)));
}

#ifndef GFX_HOST
#ifndef DISKD_SOCK
#define DISKD_SOCK "/run/diskd.sock"
#endif

static char mount[128], prefer[64];
static int mount_ro, preferred, result;		/* result: 1 ok, -1 err */

static struct disk_info *disks;
static int ndisks, maxdisks;

/* the value of " key=" in a device line */
static void field(const char *s, const char *key, char *out, size_t n)
{
	const char *p = strstr(s, key);
	size_t i = 0;

	if (p)
		for (p += strlen(key); *p && *p != ' ' && i + 1 < n; p++)
			out[i++] = *p;
	out[i] = 0;
}

static void line(const char *s)
{
	char label[40], dev[16];
	char mp[128];
	const char *p = strstr(s, " mountpoint="), *ro = strstr(s, " ro=");

	if (s[0] == '+' && p && ro && sscanf(p + 12, "%127s", mp) == 1 && mp[0] == '/' &&
	    (!mount[0] || (mount_ro && ro[4] == '0'))) {
		if (!preferred) {
			snprintf(mount, sizeof(mount), "%s", mp);
			mount_ro = ro[4] == '1';
		}
	}
	if (s[0] == '+' && p && ro && prefer[0]) {
		int fits;

		field(s, " label=", label, sizeof(label));
		field(s, " dev=", dev, sizeof(dev));
		fits = disk_matches(prefer, label, dev);
		if (fits > preferred && sscanf(p + 12, "%127s", mp) == 1 && mp[0] == '/') {
			snprintf(mount, sizeof(mount), "%s", mp);
			mount_ro = ro[4] == '1';
			preferred = fits;
		}
	}
	if (s[0] == '+' && ndisks < maxdisks) {
		struct disk_info *d = &disks[ndisks];
		char size[24];

		field(s, " dev=", d->dev, sizeof(d->dev));
		field(s, " label=", d->label, sizeof(d->label));
		field(s, " fs=", d->fs, sizeof(d->fs));
		field(s, " mountpoint=", d->mount, sizeof(d->mount));
		field(s, " size_bytes=", size, sizeof(size));
		d->size = atoll(size);
		if (d->mount[0] != '/')
			d->mount[0] = 0;
		ndisks += d->dev[0] && strcmp(d->fs, "unknown");
	}
	if (!strncmp(s, "ok", 2))
		result = 1;
	else if (!strncmp(s, "err", 3))
		result = -1;
}

/* wait: in units of 10 ms */
static int ask(struct sock *s, const char *cmd, const char *arg, int wait)
{
	int i;

	result = 0;
	if (!sock_say(s, "%s%s%s", cmd, arg ? " " : "", arg ? arg : ""))
		return 0;
	for (i = 0; i < wait && !result; i++) {
		if (!sock_read(s, line))
			return 0;
		usleep(10000);
	}
	return result == 1;
}

/* the disk made writable ahead of time, without waiting: what is asked and the answer are on their own connection,
 * read from the program's loop.  diskd takes one mount job at a time: a request that is waited for lets this finish. */
static struct sock prep = SOCK_INIT;
static int prep_step;		/* 0: nothing, 1: the list was asked for, 2: read-write */
static time_t prep_since;
static char prep_refused[128];	/* a disk that does not become writable is not asked again */

static time_t seconds(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec;
}

static void prep_end(void)
{
	sock_close(&prep);
	prep_step = 0;
}

static void prep_answer(void)
{
	if (!sock_read(&prep, line)) {
		prep_end();
		return;
	}
	if (!result) {
		if (seconds() - prep_since > 10)
			prep_end();
		return;
	}
	if (prep_step == 1 && result == 1 && mount[0] && mount_ro && strcmp(mount, prep_refused)) {
		result = 0;
		prep_step = 2;
		prep_since = seconds();
		if (!sock_say(&prep, "readwrite %s", mount))
			prep_end();
		return;
	}
	if (prep_step == 1 && !mount[0])
		prep_refused[0] = 0;	/* taken out: put in again it may well be writable */
	if (prep_step == 2 && result != 1)
		snprintf(prep_refused, sizeof(prep_refused), "%s", mount);
	prep_end();
}

static void prep_settle(void)
{
	int i;

	for (i = 0; i < 800 && prep_step; i++) {
		prep_answer();
		usleep(10000);
	}
	prep_end();
}

static int run(const char *cmd, const char *arg)
{
	struct sock s = SOCK_INIT;
	int ok;

	prep_settle();
	ok = sock_connect(&s, DISKD_SOCK) && ask(&s, cmd, arg, strcmp(cmd, "list") ? 800 : 200);	/* mounting may spin a disk up */

	sock_close(&s);
	return ok;
}
#endif

void disk_prepare(void)
{
#ifndef GFX_HOST
	static time_t asked;

	if (prep_step) {
		prep_answer();
		return;
	}
	if (seconds() - asked < 5)
		return;
	asked = seconds();
	mount[0] = 0;
	preferred = 0;
	result = 0;
	if (sock_connect(&prep, DISKD_SOCK) && sock_say(&prep, "list")) {
		prep_step = 1;
		prep_since = asked;
	} else {
		prep_end();
	}
#endif
}

void disk_prefer(const char *name)
{
#ifndef GFX_HOST
	snprintf(prefer, sizeof(prefer), "%s", name);
#else
	(void)name;
#endif
}

int disk_list(struct disk_info *d, int max)
{
#ifdef GFX_HOST
	const char *dir = getenv("APP_DISK");

	if (!dir || !max)
		return 0;
	*d = (struct disk_info){ "sda1", "TEST", "vfat", "", 16000000000LL };
	snprintf(d->mount, sizeof(d->mount), "%s", dir);
	return 1;
#else
	disks = d;
	maxdisks = max;
	ndisks = 0;
	run("list", NULL);
	maxdisks = 0;
	return ndisks;
#endif
}

int disk_eject(const char *dev)
{
#ifdef GFX_HOST
	return dev != NULL;
#else
	return run("unmount", dev);
#endif
}

int disk_writable(const char *mount)
{
#ifdef GFX_HOST
	return mount != NULL;
#else
	return run("readwrite", mount);
#endif
}

const char *disk_recordings(char *dir, size_t n, int write)
{
#ifdef GFX_HOST
	const char *d = getenv("APP_DISK");

	if (!d)
		return "disk.none";
	snprintf(dir, n, "%s/" DIR_NAME, d);
#else
	struct sock s = SOCK_INIT;
	const char *err = NULL;

	prep_settle();
	mount[0] = 0;
	preferred = 0;
	if (!sock_connect(&s, DISKD_SOCK) || !ask(&s, "list", NULL, 200) || !mount[0])
		err = "disk.none";
	else if (write && mount_ro && !ask(&s, "readwrite", mount, 800))
		err = "disk.ro";
	sock_close(&s);
	if (err)
		return err;
	snprintf(dir, n, "%s/" DIR_NAME, mount);
#endif
	if (write)
		mkdir(dir, 0755);
	return NULL;
}
