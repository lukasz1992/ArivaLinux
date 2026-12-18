/*
 * diskd.c - the disk daemon: the control socket (proto.h), device discovery, events, and the mount / unmount /
 * remount / benchmark / sleep / wake commands, which run in the worker thread (job.c).
 *
 * One main loop (poll): the listening socket, up to 4 clients, the job notify pipe, the uevent socket (block
 * subsystem; without it, and in test mode, /sys/class/block is polled every second).  A rescan compares the
 * devices in sysfs with the known ones: a new device is announced ("event add") once it has been stable for a
 * second and its node /dev/NAME exists; a vanished one gets "event remove" (after a lazy unmount of what diskd
 * mounted).  Replies are never waited for: a client that does not read is disconnected.
 *
 * Options:  -R ROOT   a test tree instead of / (sysfs, dev, proc, etc under ROOT; no mount(2), SG_IO, netlink)
 *           -S PATH   the socket (default DISKD_SOCK)
 * Config:   ROOT/etc/diskd.conf, "automount=0|1" (default 1)
 * No stdio: the messages go to stderr with say() (util.c), the options are read by hand.
 */
#define _GNU_SOURCE			/* accept4() */
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "job.h"
#include "probe.h"
#include "proto.h"
#include "util.h"

#define CL_MAX		4		/* clients at a time */
#define KNOWN_MAX	DEV_MAX		/* devices known at a time */
#define MT_MAX		16		/* mounts made by diskd */
#define MAXARG		16
#define SETTLE_MS	1000		/* a device must be stable this long before it is announced */
#define NODE_WAIT_MS	10000		/* then the announcement waits for /dev/NAME at most this long */
#define PERIOD_NL_MS	5000		/* rescan period with the uevent socket (a safety net) */
#define PERIOD_MS	1000		/* rescan period without it */
#define PENDING_MS	250		/* rescan period while a device waits for its node */

/* times are milliseconds modulo 2^32 (about 49 days): only differences are used */
struct client {
	int fd;				/* -1: free slot */
	unsigned int serial;		/* identifies the client of a job */
	int events;			/* "events" was asked */
	int wait;			/* a job of this client is running: no request is read until its reply */
	int skip;			/* dropping the rest of a too long line */
	unsigned int len;
	char buf[DISKD_LINE_MAX];
};

struct known {
	char name[NAME_MAX_D];
	unsigned long long size;	/* sectors, as in sysfs */
	int announced;			/* "event add" was sent */
	int auto_todo;			/* an automount waits for the worker */
	int mounting;			/* the automount job is queued or running: "event add" comes after it */
	unsigned long seen;		/* ms: when the device was first seen */
};

struct mnt {				/* a mount made by diskd (main thread only) */
	char dev[NAME_MAX_D];
	char mp[PATH_MAX_D];
	int made;			/* the mountpoint directory was made by diskd */
	int used;
};

static const char *sock_path = DISKD_SOCK;
static const char *root = "";
static int testmode;
static int automount = 1;		/* new devices: mounted read-only at once, then announced */
static int job_pipe[2] = { -1, -1 };
static int nl_fd = -1;
static unsigned long next_scan;		/* ms */
static unsigned int next_serial = 1;
static struct client cl[CL_MAX];
static struct known kn[KNOWN_MAX];
static int nkn;
static struct mnt mt[MT_MAX];
static struct bent bl[DEV_MAX];		/* the last scan (rescan, info): static, the main stack is small */

static volatile sig_atomic_t quit_req;	/* SIGTERM / SIGINT: unmount what diskd mounted, then exit */

static void on_quit(int sig)
{
	(void)sig;
	quit_req = 1;
}

/* /proc/mounts read whole into buf (it is small); its length, 0 if it cannot be read */
static size_t mounts_read(char *buf, size_t size)
{
	int fd = open("/proc/mounts", O_RDONLY | O_CLOEXEC);
	size_t n = 0;
	ssize_t r;

	if (fd < 0)
		return 0;
	while (n < size - 1 && (r = read(fd, buf + n, size - 1 - n)) > 0)
		n += (size_t)r;
	close(fd);
	buf[n] = 0;
	return n;
}

/* field k (0: device, 1: mount point) of the /proc/mounts line at l into out; 0 if it is missing or too long */
static int mounts_field(const char *l, int k, char *out, size_t size)
{
	size_t n;

	while (k-- > 0) {
		l += strcspn(l, " \n");
		if (*l != ' ')
			return 0;
		l++;
	}
	n = strcspn(l, " \n");
	if (!n || n >= size)
		return 0;
	memcpy(out, l, n);
	out[n] = 0;
	return 1;
}

/* one disk at shutdown: unmounted; busy: made read-only (its file system clean from here); only if even that fails
   it is detached (its data is already synced) */
static void quit_one(const char *dev, const char *mp)
{
	if (umount2(mp, 0) == 0)
		say("diskd: %s unmounted from %s", dev, mp);
	else if (mount(NULL, mp, NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0)
		say("diskd: %s busy, made read-only on %s", dev, mp);
	else if (umount2(mp, MNT_DETACH) == 0)
		say("diskd: %s busy (%s), detached from %s", dev, errstr(errno), mp);
	else
		say("diskd: %s: umount %s: %s", dev, mp, errstr(errno));
}

/* stopping (initd stops diskd after every other program, so the disks are free): write everything out and unmount
   every USB disk (/dev/sd*) mounted under /mnt: the ones this diskd mounted and those an earlier diskd did (it was
   restarted: its table is gone) */
static void quit_unmount(void)
{
	static char buf[4096];		/* (static: the main stack is small) */
	char dev[64], mp[PATH_MAX_D];

	sync();
	if (testmode)
		return;
	mounts_read(buf, sizeof(buf));
	for (const char *l = buf; *l; l += strcspn(l, "\n") + (l[strcspn(l, "\n")] != 0))
		if (mounts_field(l, 0, dev, sizeof(dev)) && mounts_field(l, 1, mp, sizeof(mp)) &&
		    !strncmp(dev, "/dev/sd", 7) && !strncmp(mp, "/mnt/", 5))
			quit_one(dev + 5, mp);
	for (int i = 0; i < MT_MAX; i++)
		if (mt[i].used) {
			if (mt[i].made)
				rmdir(mt[i].mp);	/* (fails, harmlessly, on a disk still mounted read-only) */
			mt[i].used = 0;
		}
	sync();
}

static void fatal(const char *msg)
{
	say("diskd: %s", msg);
	exit(1);
}

static unsigned long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long)ts.tv_sec * 1000UL + (unsigned long)ts.tv_nsec / 1000000UL;
}

/* ms until t, 0 when it has come */
static long ms_until(unsigned long t)
{
	long d = (long)(t - now_ms());

	return d < 0 ? 0 : d;
}

/* ---- output ------------------------------------------------------------------------------------------------ */

/* prefix + formatted text + '\n' into b; returns the length (cut to fit) */
static size_t fmt_line(char *b, size_t n, const char *pfx, const char *f, va_list ap)
{
	size_t p = strlen(pfx);
	int k;

	memcpy(b, pfx, p);
	k = vfmt(b + p, n - p - 1, f, ap);
	if (k < 0)
		k = 0;
	if ((size_t)k > n - p - 2)
		k = (int)(n - p - 2);
	b[p + k] = '\n';
	return p + k + 1;
}

static void drop(struct client *c)
{
	if (c->fd >= 0)
		close(c->fd);
	c->fd = -1;
	c->events = 0;
	c->wait = 0;
}

/* the whole buffer or nothing: a full socket or a gone client drops the client */
static void send_all(struct client *c, const char *b, size_t n)
{
	while (n && c->fd >= 0) {
		ssize_t r = send(c->fd, b, n, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			drop(c);
			return;
		}
		b += r;
		n -= (size_t)r;
	}
}

/* a data line "+ ..." */
static void line(struct client *c, const char *f, ...)
{
	char b[DISKD_LINE_OUT];
	va_list ap;
	size_t n;

	va_start(ap, f);
	n = fmt_line(b, sizeof b, "+ ", f, ap);
	va_end(ap);
	send_all(c, b, n);
}

/* the final line of a reply: "ok ..." or "err ..." */
static void endl(struct client *c, const char *f, ...)
{
	char b[DISKD_LINE_OUT];
	va_list ap;
	size_t n;

	va_start(ap, f);
	n = fmt_line(b, sizeof b, "", f, ap);
	va_end(ap);
	send_all(c, b, n);
}

/* "event ..." to every client that asked for events */
static void event(const char *f, ...)
{
	char b[DISKD_LINE_OUT];
	va_list ap;
	size_t n;
	int i;

	va_start(ap, f);
	n = fmt_line(b, sizeof b, "event ", f, ap);
	va_end(ap);
	for (i = 0; i < CL_MAX; i++)
		if (cl[i].fd >= 0 && cl[i].events)
			send_all(&cl[i], b, n);
}

/* ---- the mounts made by diskd ----------------------------------------------------------------------------- */

static struct mnt *mt_by_dev(const char *dev)
{
	int i;

	for (i = 0; i < MT_MAX; i++)
		if (mt[i].used && !strcmp(mt[i].dev, dev))
			return &mt[i];
	return NULL;
}

static struct mnt *mt_by_mp(const char *mp)
{
	int i;

	for (i = 0; i < MT_MAX; i++)
		if (mt[i].used && !strcmp(mt[i].mp, mp))
			return &mt[i];
	return NULL;
}

static void mt_add(const char *dev, const char *mp, int made)
{
	struct mnt *m = mt_by_dev(dev);
	int i;

	if (!m) {
		for (i = 0; i < MT_MAX && !m; i++)
			if (!mt[i].used)
				m = &mt[i];
	}
	if (!m)
		return;
	m->used = 1;
	copy_str(m->dev, sizeof m->dev, dev);
	copy_str(m->mp, sizeof m->mp, mp);
	m->made = made;
}

/* ---- commands ----------------------------------------------------------------------------------------------- */

static const char *devarg(const char *s)
{
	return !strncmp(s, "/dev/", 5) ? s + 5 : s;
}

/* a partition, or a disk without partitions: what info and list show */
static int device_ok(const struct bent *b)
{
	return b->is_part || !b->has_parts;
}

/* the device line of each device; with a name: that device, or the partitions of a disk with partitions.
 * An unknown name: "err no such device". */
static void do_info(struct client *c, const char *want, int list)
{
	struct devinfo d;
	char tb[DISKD_LINE_OUT];
	int n, i, cnt = 0, parts = 0;

	n = scan_blocks(bl, DEV_MAX);
	if (n < 0) {
		endl(c, "err no /sys/class/block");
		return;
	}
	if (want) {
		int found = 0;

		for (i = 0; i < n; i++)
			if (!strcmp(bl[i].name, want)) {
				found = 1;
				parts = !device_ok(&bl[i]);
			}
		if (!found) {
			endl(c, "err no such device: %s", want);
			return;
		}
	}
	for (i = 0; i < n; i++) {
		int match;

		if (!want)
			match = device_ok(&bl[i]);
		else if (parts)
			match = bl[i].is_part && !strcmp(bl[i].disk, want);
		else
			match = !strcmp(bl[i].name, want);
		if (!match || fill_info(bl[i].name, &d))
			continue;
		devinfo_format(tb, sizeof tb, &d);
		line(c, "%s", tb);
		cnt++;
	}
	endl(c, "ok %s %d", list ? "list" : "info", cnt);
}

/* the options of mount: comma separated words; returns the bad word, or NULL */
static char *job_opts(struct job *j, char *s)
{
	char *t = s;

	while (t && *t) {
		char *e = strchr(t, ',');

		if (e)
			*e++ = 0;
		if (*t) {
			if (!strcmp(t, "ro"))
				j->ro = 1;
			else if (!strcmp(t, "rw"))
				j->ro = 0;
			else
				return t;
		}
		t = e;
	}
	return NULL;
}

static int split(char *s, char **av, int max)
{
	int n = 0;

	for (;;) {
		while (*s == ' ')
			s++;
		if (!*s)
			break;
		if (n == max)
			return -1;
		av[n++] = s;
		while (*s && *s != ' ')
			s++;
		if (!*s)
			break;
		*s++ = 0;
	}
	return n;
}

static const char *usage_of(enum job_kind k)
{
	switch (k) {
	case JOB_MOUNT:
		return "err usage: mount DEV [MOUNTPOINT|-] [ro|rw]";
	case JOB_UNMOUNT:
		return "err usage: unmount DEV|MOUNTPOINT [force]";
	case JOB_BENCH:
		return "err usage: benchmark DEV|MOUNTPOINT";
	case JOB_REMOUNT_RW:
		return "err usage: readwrite DEV|MOUNTPOINT";
	case JOB_REMOUNT_RO:
		return "err usage: readonly DEV|MOUNTPOINT";
	case JOB_SLEEP:
		return "err usage: sleep DEV";
	default:
		return "err usage: wake DEV";
	}
}

/* a mount, unmount, remount, benchmark, sleep or wake: parsed here, run by the worker; the client waits for its line */
static void job_request(struct client *c, enum job_kind k, int ac, char **av)
{
	struct job j;
	const char *arg;
	int i;

	memset(&j, 0, sizeof j);
	j.kind = k;
	j.serial = c->serial;
	j.ro = 1;				/* a mount is read-only unless "rw" */
	if (k == JOB_MOUNT) {
		if (ac < 2) {
			endl(c, "%s", usage_of(k));
			return;
		}
		arg = devarg(av[1]);
		i = 2;
		if (ac > 2 && av[2][0] == '/') {
			if (strlen(av[2]) >= sizeof j.mp) {
				endl(c, "err mountpoint too long");
				return;
			}
			copy_str(j.mp, sizeof j.mp, av[2]);
			j.have_mp = 1;
			i = 3;
		} else if (ac > 2 && !strcmp(av[2], "-")) {
			i = 3;
		}
		for (; i < ac; i++) {
			char *bad = job_opts(&j, av[i]);

			if (bad) {
				endl(c, "err mount: unknown option %s", bad);
				return;
			}
		}
	} else if (k == JOB_UNMOUNT) {
		if (ac < 2 || ac > 3) {
			endl(c, "%s", usage_of(k));
			return;
		}
		if (ac == 3) {
			if (strcmp(av[2], "force")) {
				endl(c, "err unmount: unknown option %s", av[2]);
				return;
			}
			j.force = 1;
		}
		arg = av[1];
	} else if (k == JOB_SLEEP || k == JOB_WAKE) {
		if (ac != 2) {
			endl(c, "%s", usage_of(k));
			return;
		}
		arg = devarg(av[1]);
	} else {				/* benchmark, readwrite, readonly: a device or a mountpoint */
		if (ac != 2) {
			endl(c, "%s", usage_of(k));
			return;
		}
		arg = av[1];
	}
	if (k == JOB_BENCH || k == JOB_UNMOUNT || k == JOB_REMOUNT_RW || k == JOB_REMOUNT_RO) {
		if (arg[0] == '/') {
			if (strlen(arg) >= sizeof j.mp) {
				endl(c, "err mountpoint too long");
				return;
			}
			copy_str(j.mp, sizeof j.mp, arg);
			j.have_mp = 1;
		} else {
			arg = devarg(arg);
		}
	}
	if (!j.have_mp || k == JOB_MOUNT) {	/* the device: a mountpoint argument has none */
		if (!valid_name(arg)) {
			endl(c, "err bad device name: %s", arg);
			return;
		}
		copy_str(j.dev, sizeof j.dev, arg);
	}
	if (k == JOB_UNMOUNT) {
		struct mnt *m = j.have_mp ? mt_by_mp(j.mp) : mt_by_dev(j.dev);

		j.made = m ? m->made : 0;
	}
	if (job_submit(&j)) {
		endl(c, "err busy");
		return;
	}
	c->wait = 1;
}

static void cmd_help(struct client *c)
{
	line(c, "help | list | info [DEV] | events");
	line(c, "mount DEV [MOUNTPOINT|-] [ro|rw]    (read-only unless rw; always noatime, nodiratime)");
	line(c, "unmount DEV|MOUNTPOINT [force] | benchmark DEV|MOUNTPOINT");
	line(c, "readwrite DEV|MOUNTPOINT | readonly DEV|MOUNTPOINT    (remount)");
	line(c, "sleep DEV | wake DEV      (DEV: sda1, /dev/sda1; MOUNTPOINT: an absolute path)");
	endl(c, "ok help");
}

static void command(struct client *c, char *s)
{
	char *av[MAXARG];
	int ac = split(s, av, MAXARG);

	if (ac < 0) {
		endl(c, "err too many arguments");
		return;
	}
	if (!strcmp(av[0], "help"))
		cmd_help(c);
	else if (!strcmp(av[0], "list") && ac == 1)
		do_info(c, NULL, 1);
	else if (!strcmp(av[0], "info") && ac <= 2)
		do_info(c, ac == 2 ? devarg(av[1]) : NULL, 0);
	else if (!strcmp(av[0], "mount"))
		job_request(c, JOB_MOUNT, ac, av);
	else if (!strcmp(av[0], "unmount"))
		job_request(c, JOB_UNMOUNT, ac, av);
	else if (!strcmp(av[0], "readwrite"))
		job_request(c, JOB_REMOUNT_RW, ac, av);
	else if (!strcmp(av[0], "readonly"))
		job_request(c, JOB_REMOUNT_RO, ac, av);
	else if (!strcmp(av[0], "benchmark"))
		job_request(c, JOB_BENCH, ac, av);
	else if (!strcmp(av[0], "sleep"))
		job_request(c, JOB_SLEEP, ac, av);
	else if (!strcmp(av[0], "wake"))
		job_request(c, JOB_WAKE, ac, av);
	else if (!strcmp(av[0], "events") && ac == 1) {
		c->events = 1;
		endl(c, "ok stream events");
	} else {
		endl(c, "err unknown command: %s", av[0]);
	}
}

/* the complete request lines in the buffer, while no job of this client is running */
static void lines(struct client *c)
{
	while (c->fd >= 0 && !c->wait) {
		char *nl = memchr(c->buf, '\n', c->len);
		unsigned int n;

		if (c->skip) {			/* the tail of a too long line */
			if (!nl) {
				c->len = 0;
				return;
			}
			c->skip = 0;
		} else if (!nl) {
			if (c->len == sizeof c->buf) {
				endl(c, "err line too long (max %d)", DISKD_LINE_MAX - 1);
				c->skip = 1;
				c->len = 0;
			}
			return;
		} else {
			n = (unsigned int)(nl - c->buf);
			*nl = 0;
			if (n && c->buf[n - 1] == '\r')
				c->buf[--n] = 0;
			while (n && c->buf[n - 1] == ' ')
				c->buf[--n] = 0;
			if (!n)
				endl(c, "err empty");
			else if (memchr(c->buf, 0, n))
				endl(c, "err bad line (NUL byte)");
			else
				command(c, c->buf);
			if (c->fd < 0)
				return;
		}
		n = (unsigned int)(nl - c->buf) + 1;
		memmove(c->buf, c->buf + n, c->len - n);
		c->len -= n;
	}
}

static void rx(struct client *c)
{
	ssize_t r;

	if (c->len == sizeof c->buf) {		/* cannot happen (lines() cuts it), but a read of 0 bytes would drop */
		lines(c);
		if (c->fd < 0 || c->len == sizeof c->buf)
			return;
	}
	r = read(c->fd, c->buf + c->len, sizeof c->buf - c->len);
	if (r < 0 && (errno == EINTR || errno == EAGAIN))
		return;
	if (r <= 0) {
		drop(c);
		return;
	}
	c->len += (unsigned int)r;
	lines(c);
}

/* ---- jobs ---------------------------------------------------------------------------------------------------- */

static struct client *client_of(unsigned int serial)
{
	int i;

	if (!serial)
		return NULL;
	for (i = 0; i < CL_MAX; i++)
		if (cl[i].fd >= 0 && cl[i].serial == serial)
			return &cl[i];
	return NULL;
}

static void announce_now(const char *name);

/* the worker finished a job: its line goes to the client; a mount, unmount or remount becomes an event */
static struct known *kn_find(const char *name);

static void job_done(void)
{
	struct job j;
	char b[16];
	struct client *c;
	ssize_t r;

	while ((r = read(job_pipe[0], b, sizeof b)) > 0)
		;
	if (!job_take(&j))
		return;
	c = client_of(j.serial);
	if (c) {
		endl(c, "%s", j.line);
		c->wait = 0;
		lines(c);
	} else if (!j.ok) {
		say("diskd: job %d %s: %s", (int)j.kind, j.dev[0] ? j.dev : j.mp, j.line);
	}
	if (j.ok && j.kind == JOB_MOUNT && j.dev[0] && !kn_find(j.dev)) {
		/* the device went away while it was being mounted ("event remove" is already out): the new mount is
		   on a dead device, detach it at once instead of recording it */
		if (!testmode && umount2(j.evmp, MNT_DETACH) == 0 && j.made_dir)
			rmdir(j.evmp);
		say("diskd: %s gone during its mount: detached from %s", j.dev, j.evmp);
		return;
	}
	if (!c && j.kind == JOB_MOUNT && !j.serial) {	/* an automount: the device is announced after it */
		if (j.ok) {
			mt_add(j.evdev, j.evmp, j.made_dir);
			event("mount dev=%s mountpoint=%s fs=%s ro=%d", j.evdev, j.evmp, j.evfs, j.evro);
		}
		announce_now(j.dev);
	} else if (j.ok && j.kind == JOB_MOUNT) {
		mt_add(j.evdev, j.evmp, j.made_dir);
		event("mount dev=%s mountpoint=%s fs=%s ro=%d", j.evdev, j.evmp, j.evfs, j.evro);
	} else if (j.ok && (j.kind == JOB_REMOUNT_RW || j.kind == JOB_REMOUNT_RO)) {
		event("remount dev=%s mountpoint=%s ro=%d", j.evdev, j.evmp, j.evro);
	} else if (j.ok && j.kind == JOB_UNMOUNT) {
		struct mnt *m = mt_by_mp(j.evmp);

		if (m)
			m->used = 0;
		event("unmount dev=%s mountpoint=%s", j.evdev, j.evmp);
	}
}

/* ---- devices: discovery and events ------------------------------------------------------------------------- */

static struct known *kn_find(const char *name)
{
	int i;

	for (i = 0; i < nkn; i++)
		if (!strcmp(kn[i].name, name))
			return &kn[i];
	return NULL;
}

/* a device is gone: a mount made by diskd is detached (lazy: the users keep going), then "remove" */
static void gone(const struct known *k)
{
	struct mnt *m = mt_by_dev(k->name);

	if (m) {
		if (!testmode && umount2(m->mp, MNT_DETACH) == 0) {
			if (m->made)
				rmdir(m->mp);
		}
		event("unmount dev=%s mountpoint=%s", k->name, m->mp);
		m->used = 0;
	}
	if (k->announced)
		event("remove dev=%s", k->name);
}

/* "event add" for a known device; with automount, first the read-only mount is tried (job_done sends the line) */
static void announce(struct known *k)
{
	struct devinfo d;
	char tb[DISKD_LINE_OUT];

	if (fill_info(k->name, &d))
		return;				/* gone again: the next rescan drops it */
	if (automount && d.fs != FS_UNKNOWN && !d.mounted) {
		k->auto_todo = 1;		/* read-only, dirty or not */
		return;
	}
	k->announced = 1;
	devinfo_format(tb, sizeof tb, &d);
	event("add %s", tb);
}

static void announce_now(const char *name)
{
	struct known *k = kn_find(name);

	if (!k)
		return;
	k->mounting = 0;
	k->auto_todo = 0;
	k->announced = 1;
	{
		struct devinfo d;
		char tb[DISKD_LINE_OUT];

		if (!fill_info(name, &d)) {
			devinfo_format(tb, sizeof tb, &d);
			event("add %s", tb);
		}
	}
}

static void try_automount(struct known *k)
{
	struct job j;

	memset(&j, 0, sizeof j);
	j.kind = JOB_MOUNT;
	j.serial = 0;
	j.ro = 1;
	copy_str(j.dev, sizeof j.dev, k->name);
	if (job_submit(&j) == 0) {
		k->auto_todo = 0;
		k->mounting = 1;
	}
}

static void rescan(void)
{
	int n, i, j;
	unsigned long now = now_ms(), next;
	int pending = 0;

	n = scan_blocks(bl, DEV_MAX);
	if (n < 0)
		n = 0;
	for (i = 0; i < nkn;) {			/* gone, or another size: out (and back in below if it is still there) */
		int found = 0;

		for (j = 0; j < n && !found; j++)
			found = device_ok(&bl[j]) && !strcmp(bl[j].name, kn[i].name) && bl[j].size == kn[i].size;
		if (found) {
			i++;
			continue;
		}
		gone(&kn[i]);
		kn[i] = kn[--nkn];
	}
	for (j = 0; j < n; j++) {
		if (!device_ok(&bl[j]) || kn_find(bl[j].name) || nkn == KNOWN_MAX)
			continue;
		memset(&kn[nkn], 0, sizeof kn[nkn]);
		copy_str(kn[nkn].name, sizeof kn[nkn].name, bl[j].name);
		kn[nkn].size = bl[j].size;
		kn[nkn].seen = now;
		nkn++;
	}
	for (i = 0; i < nkn; i++) {
		struct known *k = &kn[i];

		if (!k->announced && !k->mounting) {
			if (now - k->seen < SETTLE_MS || (!node_exists(k->name) && now - k->seen < NODE_WAIT_MS))
				pending = 1;
			else
				announce(k);
		}
		if (k->auto_todo) {
			try_automount(k);
			if (k->auto_todo)
				pending = 1;
		}
	}
	next = now + (nl_fd >= 0 ? PERIOD_NL_MS : PERIOD_MS);
	if (pending && (long)(next - (now + PENDING_MS)) > 0)
		next = now + PENDING_MS;
	next_scan = next;
}

static int has_block(const char *b, size_t n)
{
	const char *end = b + n;

	while (b < end) {
		const char *z = memchr(b, 0, (size_t)(end - b));
		size_t l = z ? (size_t)(z - b) : (size_t)(end - b);

		if (l == 15 && !memcmp(b, "SUBSYSTEM=block", 15))
			return 1;
		if (!z)
			break;
		b = z + 1;
	}
	return 0;
}

/* the kernel's uevents from the block subsystem: a rescan soon (they come in bursts) */
static void nl_read(void)
{
	static char b[4096];
	int i, changed = 0;

	for (i = 0; i < 64; i++) {
		struct sockaddr_nl sa;
		socklen_t sl = sizeof sa;
		ssize_t r = recvfrom(nl_fd, b, sizeof b, MSG_DONTWAIT, (struct sockaddr *)&sa, &sl);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			if (errno == ENOBUFS)
				changed = 1;
			break;
		}
		if (sa.nl_pid == 0 && has_block(b, (size_t)r))
			changed = 1;
	}
	if (changed) {
		unsigned long t = now_ms() + 100;

		if ((long)(next_scan - t) > 0)
			next_scan = t;
	}
}

static int nl_open(void)
{
	struct sockaddr_nl a;
	int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);

	if (fd < 0)
		return -1;
	memset(&a, 0, sizeof a);
	a.nl_family = AF_NETLINK;
	a.nl_groups = 1;			/* the kernel's uevent group */
	if (bind(fd, (struct sockaddr *)&a, sizeof a)) {
		close(fd);
		return -1;
	}
	return fd;
}

/* ---- configuration and the socket ------------------------------------------------------------------------- */

/* one line of ROOT/etc/diskd.conf: "key=value", '#' comments.  Keys: automount (0 or 1) */
static int conf_line(char *l, void *arg)
{
	char *eq, *v;
	size_t n = strlen(l);

	(void)arg;
	while (n && (l[n - 1] == ' ' || l[n - 1] == '\r'))
		l[--n] = 0;
	if (!n || l[0] == '#')
		return 0;
	eq = strchr(l, '=');
	if (!eq) {
		say("diskd: diskd.conf: no '=' in: %s", l);
		return 0;
	}
	*eq = 0;
	v = eq + 1;
	if (!strcmp(l, "automount") && (!strcmp(v, "0") || !strcmp(v, "1")))
		automount = !strcmp(v, "1");
	else
		say("diskd: diskd.conf: bad line: %s=%s", l, v);
	return 0;
}

static void conf_read(void)
{
	char p[256];

	fmt(p, sizeof p, "%s/etc/diskd.conf", root);
	each_line(p, conf_line, NULL);
}

static int sock_open(const char *path)
{
	struct sockaddr_un a;
	mode_t um;
	int fd, r;

	if (strlen(path) >= sizeof a.sun_path)
		return -1;
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	memcpy(a.sun_path, path, strlen(path) + 1);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	unlink(path);				/* a stale socket of an earlier diskd */
	um = umask(077);			/* created 0600: never a window with a wider mode */
	r = bind(fd, (struct sockaddr *)&a, sizeof a);
	umask(um);
	if (r || chmod(path, 0600) || listen(fd, CL_MAX)) {
		close(fd);
		return -1;
	}
	return fd;
}

static void accept_one(int ls)
{
	int fd = accept4(ls, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK), i;

	if (fd < 0)
		return;
	for (i = 0; i < CL_MAX; i++)
		if (cl[i].fd < 0) {
			memset(&cl[i], 0, sizeof cl[i]);
			cl[i].fd = fd;
			cl[i].serial = next_serial;
			next_serial++;
			if (!next_serial)
				next_serial = 1;
			return;
		}
	send(fd, "err too many clients\n", 21, MSG_DONTWAIT | MSG_NOSIGNAL);	/* best effort: closed anyway */
	close(fd);
}

static void usage(void)
{
#ifdef DISKD_TEST
	say("usage: diskd [-R ROOT] [-S SOCKET]");
#else
	say("usage: diskd (no arguments)");
#endif
	exit(2);
}

#ifdef DISKD_TEST
/* -R ROOT, -S PATH; each also as -RROOT, -SPATH */
static void options(int argc, char **argv)
{
	int i;

	for (i = 1; i < argc; i++) {
		const char *a = argv[i], *v;

		if (a[0] != '-' || (a[1] != 'R' && a[1] != 'S'))
			usage();
		if (a[2])
			v = a + 2;
		else if (++i < argc)
			v = argv[i];
		else
			usage();
		if (a[1] == 'R')
			root = v;
		else
			sock_path = v;
	}
}
#else
static void options(int argc, char **argv)
{
	(void)argv;
	if (argc > 1)
		usage();
}
#endif

int main(int argc, char **argv)
{
	struct pollfd p[3 + CL_MAX];
	int slot[3 + CL_MAX];
	int ls, i;
	int first_cl;

	for (i = 0; i < CL_MAX; i++)	/* free slots (a zeroed slot would be fd 0: stdin, "occupied" for good) */
		cl[i].fd = -1;
	options(argc, argv);
	testmode = root[0] != 0;
	signal(SIGPIPE, SIG_IGN);
	{
		struct sigaction sa = { .sa_handler = on_quit };	/* no SA_RESTART: poll() returns at once */

		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
	}
	probe_root(root);
	if (pipe2(job_pipe, O_NONBLOCK | O_CLOEXEC))
		fatal("pipe");
	job_init(job_pipe[1], testmode);
	if (job_start())
		fatal("no worker thread");
	ls = sock_open(sock_path);
	if (ls < 0) {
		say("diskd: socket: %s", errstr(errno));
		return 1;
	}
	if (!testmode) {
		nl_fd = nl_open();
		if (nl_fd < 0)
			say("diskd: no uevent socket: polling /sys/class/block every second");
	}
	conf_read();
	rescan();
	for (;;) {
		long to = ms_until(next_scan);
		int n = 0, k;

		if (quit_req) {
			quit_unmount();
			return 0;
		}
		if (to > 1000)
			to = 1000;
		p[n].fd = ls;
		p[n].events = POLLIN;
		p[n].revents = 0;
		slot[n++] = -1;
		p[n].fd = job_pipe[0];
		p[n].events = POLLIN;
		p[n].revents = 0;
		slot[n++] = -1;
		if (nl_fd >= 0) {
			p[n].fd = nl_fd;
			p[n].events = POLLIN;
			p[n].revents = 0;
			slot[n++] = -1;
		}
		first_cl = n;
		for (i = 0; i < CL_MAX; i++)
			if (cl[i].fd >= 0) {
				p[n].fd = cl[i].fd;
				p[n].events = cl[i].wait ? 0 : POLLIN;	/* hang-ups are reported anyway */
				p[n].revents = 0;
				slot[n++] = i;
			}
		k = poll(p, (nfds_t)n, (int)to);
		if (k < 0) {
			if (errno == EINTR)
				continue;
			say("diskd: poll: %s", errstr(errno));
			return 1;
		}
		if (p[0].revents & POLLIN)
			accept_one(ls);
		if (p[1].revents)
			job_done();
		if (nl_fd >= 0 && p[2].revents)
			nl_read();
		for (i = first_cl; i < n; i++) {
			struct client *c = &cl[slot[i]];

			if (!p[i].revents || c->fd != p[i].fd)
				continue;
			if (p[i].revents & POLLIN)
				rx(c);
			else
				drop(c);		/* POLLHUP / POLLERR / POLLNVAL */
		}
		if (!ms_until(next_scan))
			rescan();
	}
}
