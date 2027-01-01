/*
 * job.c - the worker thread (job.h).  Runs mount(2), umount2(2), remount, sync, the benchmark and SG_IO on its own
 * 64 KiB stack; the benchmark's 64 KiB buffer is on the heap.
 * Test mode (-R): every check runs, then the syscall is replaced by "err test mode: ...".  No directory is made
 * and no process is stopped in test mode.
 * The hand-off: job_submit writes the job and one byte to the request pipe; the worker blocks in read() on it.
 * The job slot (jstate, jb) is written by the main thread only while it is idle (0), and by the worker only
 * between the request and the notify byte; the pipe syscalls order the two.
 */
#define _GNU_SOURCE			/* umount2(), pipe2() */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <scsi/sg.h>
#include <sys/wait.h>
#include "job.h"
#include "util.h"

#define BENCH_BLK	65536U		/* one write: 64 KiB */
#define BENCH_RBLK	262144U		/* one read: 256 KiB (mmap: exactly 64 pages, also on no-MMU) */
#define BENCH_BLOCKS	256		/* 256 x 64 KiB = 16 MiB */
#define BENCH_MIB	16
#define BENCH_FILE	".diskd-bench"
#define WORKER_STACK	(32 * 1024)

static volatile int jstate;		/* 0 idle, 1 queued, 2 running, 3 finished (the result is in jb) */
static struct job jb;
static int req_r = -1;			/* the worker reads one byte per job here */
static int req_w = -1;
static int notify = -1;
static int testmode;

void job_init(int notify_fd, int test)
{
	notify = notify_fd;
	testmode = test;
}

static void fail(struct job *j, const char *f, ...)
{
	va_list ap;

	j->ok = 0;
	memcpy(j->line, "err ", 4);
	va_start(ap, f);
	vfmt(j->line + 4, sizeof j->line - 4, f, ap);
	va_end(ap);
}

static void good(struct job *j, const char *f, ...)
{
	va_list ap;

	j->ok = 1;
	memcpy(j->line, "ok ", 3);
	va_start(ap, f);
	vfmt(j->line + 3, sizeof j->line - 3, f, ap);
	va_end(ap);
}

/* microseconds, modulo 2^32 (about 71 minutes): only differences are used, which stay right across a wrap */
static unsigned long mono_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long)ts.tv_sec * 1000000UL + (unsigned long)ts.tv_nsec / 1000UL;
}

/* a default mountpoint: /mnt/LABEL when the label is a plain name and free, else /mnt/NAME */
static int default_mp(const struct devinfo *d, char *mp, size_t n)
{
	char c[PATH_MAX_D];
	const char *s;
	int ok = d->label[0] != 0;

	for (s = d->label; ok && *s; s++)
		ok = (*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '-' || *s == '_';
	if (ok) {
		fmt(c, sizeof c, "/mnt/%s", d->label);
		if (mp_is_free(c)) {
			copy_str(mp, n, c);
			return 1;
		}
	}
	fmt(c, sizeof c, "/mnt/%s", d->name);
	if (!mp_is_free(c))
		return 0;
	copy_str(mp, n, c);
	return 1;
}

static int under(const char *path, const char *mp, size_t ml)
{
	return !strncmp(path, mp, ml) && (path[ml] == 0 || path[ml] == '/');
}

struct users {
	const char *mp;
	size_t ml;
	int sig;
	int n;
	int hit;
	char p[64];
};

/* one open file or the cwd of a process: under the mountpoint? */
static int fd_hit(const char *name, void *arg)
{
	struct users *u = arg;
	char q[320], l[256];
	ssize_t r;

	fmt(q, sizeof q, "%s/%s", u->p, name);
	r = readlink(q, l, sizeof l - 1);
	if (r > 0) {
		l[r] = 0;
		u->hit = under(l, u->mp, u->ml);
	}
	return u->hit;
}

static int proc_one(const char *name, void *arg)
{
	struct users *u = arg;
	unsigned long long pid = 0;
	char l[256];
	ssize_t r;

	if (!dec_u64(name, &pid) || pid <= 1 || pid == (unsigned long long)getpid())	/* never init, never ourselves */
		return 0;
	fmt(u->p, sizeof u->p, "/proc/%llu/cwd", pid);
	u->hit = 0;
	r = readlink(u->p, l, sizeof l - 1);
	if (r > 0) {
		l[r] = 0;
		u->hit = under(l, u->mp, u->ml);
	}
	if (!u->hit) {
		fmt(u->p, sizeof u->p, "/proc/%llu/fd", pid);
		each_dirent(u->p, fd_hit, u);
	}
	if (u->hit && kill((pid_t)pid, u->sig) == 0)
		u->n++;
	return 0;
}

/* sends sig to the processes whose working directory or open files are under mp; returns how many */
static int users_of(const char *mp, int sig)
{
	struct users u;

	u.mp = mp;
	u.ml = strlen(mp);
	u.sig = sig;
	u.n = 0;
	u.hit = 0;
	each_dirent("/proc", proc_one, &u);
	return u.n;
}

/* diskd's domain: disks are mounted and handled only under /mnt (a client cannot unmount /dev or remount / read-only
   through diskd).  mp: a mount point from /proc/mounts (canonical) or, for a new mount, the path asked for: what it
   resolves to (its parent if it does not exist yet), so /mnt/x as a symlink to /etc is refused */
static int under_mnt(const char *mp, int resolve)
{
	char buf[PATH_MAX], parent[PATH_MAX_D], *slash;	/* realpath() writes up to PATH_MAX */
	const char *p = mp;

	if (testmode)
		return 1;
	if (resolve) {
		if (!realpath(mp, buf)) {
			copy_str(parent, sizeof parent, mp);
			slash = strrchr(parent, '/');
			if (!slash || slash == parent || !realpath((*slash = 0, parent), buf))
				return 0;
			return !strcmp(buf, "/mnt") || !strncmp(buf, "/mnt/", 5);
		}
		p = buf;
	}
	return !strncmp(p, "/mnt/", 5) && p[5];
}

static void do_mount(struct job *j)
{
	struct devinfo d;
	char mp[PATH_MAX_D], type[16], path[64];
	unsigned long flags = 0;
	int made = 0, dirty;
	struct stat st;

	if (!valid_name(j->dev)) {
		fail(j, "bad device name");
		return;
	}
	if (fill_info(j->dev, &d)) {
		fail(j, "no such device: %s", j->dev);
		return;
	}
	if (!d.is_part && disk_has_parts(d.disk)) {
		fail(j, "%s has partitions: mount one of them", d.name);
		return;
	}
	if (!node_exists(j->dev)) {
		fail(j, "no /dev/%s", j->dev);
		return;
	}
	if (d.mounted) {
		fail(j, "already mounted at %s", d.mountpoint);
		return;
	}
	if (d.fs == FS_UNKNOWN) {
		fail(j, "unknown file system");
		return;
	}
	copy_str(type, sizeof type, fs_name(d.fs));
	if (!fs_supported(type) && (d.fs == FS_EXT2 || d.fs == FS_EXT3) && fs_supported("ext4"))
		copy_str(type, sizeof type, "ext4");	/* the ext4 driver reads ext2 and ext3 too */
	if (!fs_supported(type)) {
		fail(j, "fs not supported: %s", fs_name(d.fs));
		return;
	}

	if (j->have_mp) {
		if (!mp_valid(j->mp)) {
			fail(j, "bad mountpoint: %s (absolute, no . or .. parts)", j->mp);
			return;
		}
		copy_str(mp, sizeof mp, j->mp);
		if (!under_mnt(mp, 1)) {
			fail(j, "mountpoint not under /mnt: %s", j->mp);
			return;
		}
	} else if (!default_mp(&d, mp, sizeof mp)) {
		fail(j, "no free default mountpoint (give one: mount %s /mnt/NAME)", d.name);
		return;
	}

	/* a dirty file system is mounted like any other: the reply says so (state_before=dirty) */
	dirty = d.state == ST_DIRTY;
	if (d.fs == FS_NTFS && !j->ro && !j->force && !ntfs_journal_clean(d.name)) {
		if (j->serial) {
			fail(j, "ntfs journal not clean: remove the disk safely in Windows, or mount rw force");
			return;
		}
		j->ro = 1;				/* automount: read-only instead */
	}
	if (stat(mp, &st) == 0) {
		if (!S_ISDIR(st.st_mode)) {
			fail(j, "not a directory: %s", mp);
			return;
		}
		if (mount_find(mp, 0, NULL, 0, NULL, 0, NULL)) {
			fail(j, "mountpoint in use: %s", mp);
			return;
		}
	} else if (errno != ENOENT) {
		fail(j, "stat %s: %s", mp, errstr(errno));
		return;
	} else if (testmode) {
		;				/* test mode: no directory is made */
	} else if (mkdir(mp, 0755)) {
		fail(j, "mkdir %s: %s", mp, errstr(errno));
		return;
	} else {
		made = 1;
	}

	if (testmode) {
		fail(j, "test mode: mount(2) not called (would mount %s at %s fs=%s ro=%d%s)", d.name, mp, type,
		     j->ro, dirty ? " state_before=dirty" : "");
		return;
	}
	if (j->ro)
		flags |= MS_RDONLY;
	flags |= MS_NOATIME | MS_NODIRATIME;		/* every mount: no access times written (flash, spinning disks) */
	fmt(path, sizeof path, "/dev/%s", d.name);
	if (mount(path, mp, type, flags, NULL)) {
		int e = errno;

		if (made)
			rmdir(mp);
		fail(j, "mount: %s", errstr(e));
		return;
	}
	j->made_dir = made;
	j->evro = j->ro;
	copy_str(j->evdev, sizeof j->evdev, d.name);
	copy_str(j->evmp, sizeof j->evmp, mp);
	copy_str(j->evfs, sizeof j->evfs, type);
	good(j, "mount dev=%s mountpoint=%s fs=%s ro=%d%s", d.name, mp, fs_name(d.fs), j->ro,
	     dirty ? " state_before=dirty" : "");
}

static void do_unmount(struct job *j)
{
	char src[256] = "", mp[PATH_MAX_D];
	unsigned fl = 0;
	int found, e;

	if (j->have_mp)
		found = mount_find(j->mp, 0, src, sizeof src, mp, sizeof mp, &fl);
	else
		found = mount_find(j->dev, 1, src, sizeof src, mp, sizeof mp, &fl);
	if (!found) {
		fail(j, "not mounted: %s", j->have_mp ? j->mp : j->dev);
		return;
	}
	if (!under_mnt(mp, 0)) {
		fail(j, "not a disk mount (not under /mnt): %s", mp);
		return;
	}
	copy_str(j->evmp, sizeof j->evmp, mp);
	j->evdev[0] = 0;
	if (!strncmp(src, "/dev/", 5))
		copy_str(j->evdev, sizeof j->evdev, src + 5);
	if (testmode) {
		fail(j, "test mode: umount2 not called (would unmount %s)", mp);
		return;
	}
	if (j->force) {
		users_of(mp, SIGTERM);
		sleep(1);
		users_of(mp, SIGKILL);
	}
	sync();
	if (umount2(mp, 0)) {
		e = errno;
		if (e == EBUSY) {
			fail(j, "busy: %s is in use (unmount %s force stops the users)", mp, mp);
			return;
		}
		fail(j, "umount %s: %s", mp, errstr(e));
		return;
	}
	if (j->made)
		rmdir(mp);
	good(j, "unmount dev=%s mountpoint=%s", j->evdev, mp);
}

/* remount rw or ro in place (MS_REMOUNT); the mount's noatime and sync flags are kept.  ro with files open for writing
 * gives "err busy" (EBUSY) and nothing changes.  rw: an NTFS with an unfinished journal needs force. */
static void do_remount(struct job *j, int rw)
{
	char src[256] = "", mp[PATH_MAX_D];
	unsigned fl = 0;
	unsigned long flags = MS_REMOUNT;

	if (!(j->have_mp ? mount_find(j->mp, 0, src, sizeof src, mp, sizeof mp, &fl)
			 : mount_find(j->dev, 1, src, sizeof src, mp, sizeof mp, &fl))) {
		fail(j, "not mounted: %s", j->have_mp ? j->mp : j->dev);
		return;
	}
	if (!under_mnt(mp, 0)) {
		fail(j, "not a disk mount (not under /mnt): %s", mp);
		return;
	}
	copy_str(j->evmp, sizeof j->evmp, mp);
	j->evdev[0] = 0;
	if (!strncmp(src, "/dev/", 5))
		copy_str(j->evdev, sizeof j->evdev, src + 5);
	if (fl & MNT_F_NOATIME)
		flags |= MS_NOATIME;
	if (fl & MNT_F_NODIRATIME)
		flags |= MS_NODIRATIME;
	if (fl & MNT_F_SYNC)
		flags |= MS_SYNCHRONOUS;
	if (!rw)
		flags |= MS_RDONLY;
	if (rw && !j->force && j->evdev[0]) {
		struct devinfo d;

		if (!fill_info(j->evdev, &d) && d.fs == FS_NTFS && !ntfs_journal_clean(j->evdev)) {
			fail(j, "ntfs journal not clean: remove the disk safely in Windows, or readwrite %s force", j->evdev);
			return;
		}
	}
	if (testmode) {
		fail(j, "test mode: mount(2) not called (would remount %s %s)", mp, rw ? "rw" : "ro");
		return;
	}
	if (!rw)
		sync();				/* the data reach the disk before the file system goes read-only */
	if (mount(NULL, mp, NULL, flags, NULL)) {
		int e = errno;

		if (!rw && e == EBUSY)
			fail(j, "busy: files open for writing (%s stays rw)", mp);
		else
			fail(j, "remount %s %s: %s", mp, rw ? "rw" : "ro", errstr(e));
		return;
	}
	j->evro = !rw;
	good(j, "%s dev=%s mountpoint=%s ro=%d", rw ? "readwrite" : "readonly", j->evdev, mp, !rw);
}

static void do_bench(struct job *j)
{
	char src[256] = "", mp[PATH_MAX_D], file[PATH_MAX_D + 32], dev[NAME_MAX_D] = "-", p[96];
	int found, fd, i;
	unsigned fl = 0;
	unsigned char *buf, *rbuf;
	const char *err = NULL;
	unsigned long t0, t1, t2, t3, wus, rus;

	if (j->have_mp) {
		found = mount_find(j->mp, 0, src, sizeof src, mp, sizeof mp, &fl);
		if (!found && testmode) {		/* test mode: any existing directory will do */
			struct stat st;

			if (!stat(j->mp, &st) && S_ISDIR(st.st_mode)) {
				copy_str(mp, sizeof mp, j->mp);
				found = 1;
			}
		}
		if (!found) {
			fail(j, "not a mountpoint: %s", j->mp);
			return;
		}
	} else {
		if (!valid_name(j->dev)) {
			fail(j, "bad device name");
			return;
		}
		found = mount_find(j->dev, 1, src, sizeof src, mp, sizeof mp, &fl);
		if (!found) {
			fail(j, "not mounted: %s (benchmark needs a mounted file system)", j->dev);
			return;
		}
	}
	if (!under_mnt(mp, 0)) {
		fail(j, "not a disk mount (not under /mnt): %s", mp);
		return;
	}
	if (fl & MNT_F_RO) {
		fail(j, "mounted read-only (use readwrite %s)", j->have_mp ? mp : j->dev);
		return;
	}
	if (!strncmp(src, "/dev/", 5))
		copy_str(dev, sizeof dev, src + 5);
	fmt(file, sizeof file, "%s/%s", mp, BENCH_FILE);
	buf = mmap(NULL, BENCH_BLK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);	/* 16 pages, exactly */
	if (buf == MAP_FAILED) {
		fail(j, "no memory");
		return;
	}
	memset(buf, 0xA5, BENCH_BLK);

	/* earlier writes to this file system go out first, so they are not counted */
	fd = open(mp, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || syncfs(fd))
		sync();
	if (fd >= 0)
		close(fd);

	/* the write goes through the page cache (as a file copy does); the fsync at the end is in the time */
	unlink(file);			/* one left behind; never through a link the disk holds under this name */
	fd = open(file, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		munmap(buf, BENCH_BLK);
		fail(j, "open %s: %s", file, errstr(errno));
		return;
	}
	t0 = mono_us();
	for (i = 0; i < BENCH_BLOCKS && !err; i++) {
		ssize_t r = write(fd, buf, BENCH_BLK);

		if (r < 0)
			err = errstr(errno);
		else if ((size_t)r != BENCH_BLK)
			err = "short write (no space left?)";
	}
	if (!err && fsync(fd))
		err = errstr(errno);
	t1 = mono_us();
	if (!err)
		posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);	/* (written out by the fsync: the 16 MiB do not stay in the page cache) */
	if (close(fd) && !err)
		err = errstr(errno);
	if (err) {
		unlink(file);
		munmap(buf, BENCH_BLK);
		fail(j, "write: %s", err);
		return;
	}

	/* the cache is dropped (3 = page cache, dentries, inodes): the read comes from the disk */
	sync();
	fmt(p, sizeof p, "%s/proc/sys/vm/drop_caches", probe_root_get());
	fd = open(p, O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (write(fd, "3\n", 2) != 2 && !testmode)
			say("diskd: benchmark: drop_caches: %s (the read may come from the cache)\n", errstr(errno));
		close(fd);
	}
	munmap(buf, BENCH_BLK);
	rbuf = mmap(NULL, BENCH_RBLK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (rbuf == MAP_FAILED) {
		unlink(file);
		fail(j, "no memory");
		return;
	}

	fd = open(file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		unlink(file);
		munmap(rbuf, BENCH_RBLK);
		fail(j, "open %s for reading: %s", file, errstr(errno));
		return;
	}
	t2 = mono_us();
	for (i = 0; i < (int)(BENCH_BLOCKS * BENCH_BLK / BENCH_RBLK) && !err; i++) {	/* 64 x 256 KiB = the 256 blocks */
		ssize_t r = read(fd, rbuf, BENCH_RBLK);

		if (r < 0)
			err = errstr(errno);
		else if ((size_t)r != BENCH_RBLK)
			err = "short read";
	}
	t3 = mono_us();
	posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	close(fd);
	unlink(file);
	munmap(rbuf, BENCH_RBLK);
	if (err) {
		fail(j, "read: %s", err);
		return;
	}

	/* MB/s, whole numbers rounded down: 16 MiB in d microseconds is 16 * 10^6 / d MiB/s */
	if (t1 == t0)
		t1 = t0 + 1;
	if (t3 == t2)
		t3 = t2 + 1;
	wus = BENCH_MIB * 1000000UL / (t1 - t0);
	rus = BENCH_MIB * 1000000UL / (t3 - t2);
	good(j, "write_mibs=%u read_mibs=%u dev=%s", (unsigned)wus, (unsigned)rus, dev);
}

/* START STOP UNIT through SG_IO: start 0 spins the disk down, 1 spins it up; the disk, not a partition */
static void do_sg(struct job *j, int start)
{
	struct devinfo d;
	unsigned char cdb[6] = { 0x1B, 0, 0, 0, 0, 0 }, sense[32];
	sg_io_hdr_t h;
	char p[64];
	int fd;

	if (!valid_name(j->dev)) {
		fail(j, "bad device name");
		return;
	}
	if (fill_info(j->dev, &d)) {
		fail(j, "no such device: %s", j->dev);
		return;
	}
	if (d.type != TY_ROTATING) {
		fail(j, "not rotational (%s is %s)", d.name, type_name(d.type));
		return;
	}
	if (testmode) {
		fail(j, "test mode: SG_IO not called (would %s %s)", start ? "wake" : "sleep", d.disk);
		return;
	}
	cdb[4] = start ? 1 : 0;		/* START=1; IMMED 0, POWER CONDITION 0, LOEJ 0 */
	sync();
	fmt(p, sizeof p, "/dev/%s", d.disk);
	fd = open(p, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fail(j, "open %s: %s", p, errstr(errno));
		return;
	}
	memset(&h, 0, sizeof h);
	memset(sense, 0, sizeof sense);
	h.interface_id = 'S';
	h.dxfer_direction = SG_DXFER_NONE;
	h.cmd_len = sizeof cdb;
	h.cmdp = cdb;
	h.mx_sb_len = sizeof sense;
	h.sbp = sense;
	h.timeout = 30000;
	if (ioctl(fd, SG_IO, &h) < 0) {
		int e = errno;

		close(fd);
		fail(j, "SG_IO: %s", errstr(e));
		return;
	}
	close(fd);
	if (h.status || h.host_status || h.driver_status) {
		fail(j, "START STOP UNIT failed (status=%u host=%u driver=%u)", (unsigned)h.status,
		     (unsigned)h.host_status, (unsigned)h.driver_status);
		return;
	}
	good(j, "%s dev=%s disk=%s", start ? "wake" : "sleep", d.name, d.disk);
}

/* aliupdate with these arguments: its wait status; -1: it did not run (j has the error) */
static int aliupdate(struct job *j, char *const argv[])
{
	extern char **environ;
	pid_t pid;
	int st, e;

	e = posix_spawn(&pid, ALIUPDATE, NULL, NULL, argv, environ);
	if (e) {
		fail(j, "autoupgrade: %s: %s", ALIUPDATE, errstr(e));
		return -1;
	}
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR) {
			fail(j, "autoupgrade: waitpid: %s", errstr(errno));
			return -1;
		}
	return st;
}

/* FORCE_FILE leaves the disk (mounted read-only: read-write for the moment); 0, or the errno */
static int force_remove(struct job *j, const char *force)
{
	int e;

	j->have_mp = 1;				/* do_remount: by j->mp */
	if (j->ro) {
		do_remount(j, 1);
		if (!j->ok)
			return EROFS;
	}
	e = unlink(force) ? errno : 0;
	sync();
	if (j->ro)
		do_remount(j, 0);
	return e;
}

/*
 * autoupgrade: UPGRADE_FILE in the root of mountpoint j->mp (device j->dev, mounted read-only when j->ro) goes to the
 * flash with aliupdate -p -d: it checks the whole file before it writes anything, deletes it after a good write (a
 * read-only mount is remounted read-write for it and back) and restarts the box: it does not come back (j->reboot).
 * It returns 0 only when the flash held all of the file already.  Failed: the file stays, no restart.  A file that
 * cannot be deleted does no harm: nothing is written again.
 * With FORCE_FILE next to it the settings are erased (no -p).  FORCE_FILE is deleted first, once the image is known to be
 * good; if that fails, nothing is written: it would erase the settings and restart again at every start.
 */
static void do_upgrade(struct job *j)
{
	char file[PATH_MAX_D + sizeof(UPGRADE_FILE) + 1], force[PATH_MAX_D + sizeof(FORCE_FILE) + 1];
	char *keep[] = { "aliupdate", "-p", "-d", file, NULL };	/* -p: the settings stay */
	char *wipe[] = { "aliupdate", "-d", file, NULL };
	char *check[] = { "aliupdate", "-c", file, NULL };
	struct stat s;
	int st, e, forced;

	fmt(file, sizeof file, "%s/%s", j->mp, UPGRADE_FILE);
	fmt(force, sizeof force, "%s/%s", j->mp, FORCE_FILE);
	copy_str(j->evdev, sizeof j->evdev, j->dev);
	copy_str(j->evmp, sizeof j->evmp, j->mp);
	forced = !stat(force, &s) && S_ISREG(s.st_mode);
	if (testmode) {
		fail(j, "test mode: aliupdate not run (would write %s, settings %s)", file, forced ? "erased" : "kept");
		return;
	}
	if (forced) {
		st = aliupdate(j, check);
		if (st == -1)
			return;
		if (st) {
			fail(j, "autoupgrade: %s refused (status %d): nothing written, %s stays", file, st, FORCE_FILE);
			return;
		}
		e = force_remove(j, force);
		copy_str(j->evdev, sizeof j->evdev, j->dev);
		if (e) {
			fail(j, "autoupgrade: %s cannot be deleted (%s): nothing written", force, errstr(e));
			return;
		}
		say("diskd: autoupgrade: %s: the settings will be erased", force);
	}
	/* aliupdate -d remounts read-write by itself: not on an NTFS whose journal that would empty */
	if (j->ro) {
		struct devinfo d;

		if (!fill_info(j->dev, &d) && d.fs == FS_NTFS && !ntfs_journal_clean(j->dev)) {
			keep[2] = file;
			keep[3] = NULL;
		}
	}
	say("diskd: autoupgrade: %s: running " ALIUPDATE, file);
	st = aliupdate(j, forced ? wipe : keep);
	if (st == -1)
		return;
	if (WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM) {	/* written; initd is ending all programs */
		j->reboot = 1;
		good(j, "upgrade dev=%s file=%s written, file removed, restarting", j->dev, UPGRADE_FILE);
		return;
	}
	if (!WIFEXITED(st) || WEXITSTATUS(st)) {
		fail(j, "autoupgrade: aliupdate failed (status %d): %s stays, no reboot", st, file);
		return;
	}
	if (!access(file, F_OK)) {
		fail(j, "autoupgrade: the flash holds it already, but %s cannot be deleted - remove it by hand", file);
		return;
	}
	good(j, "upgrade dev=%s file=%s is in the flash, file removed", j->dev, UPGRADE_FILE);
}

static void run(struct job *j)
{
	switch (j->kind) {
	case JOB_MOUNT:
		do_mount(j);
		break;
	case JOB_UNMOUNT:
		do_unmount(j);
		break;
	case JOB_REMOUNT_RW:
		do_remount(j, 1);
		break;
	case JOB_REMOUNT_RO:
		do_remount(j, 0);
		break;
	case JOB_BENCH:
		do_bench(j);
		break;
	case JOB_SLEEP:
		do_sg(j, 0);
		break;
	case JOB_WAKE:
		do_sg(j, 1);
		break;
	case JOB_UPGRADE:
		do_upgrade(j);
		break;
	default:
		fail(j, "internal: no such job");
		break;
	}
}

static void *worker(void *arg)
{
	(void)arg;
	for (;;) {
		struct job j;
		char c = 'j';
		ssize_t r;

		do
			r = read(req_r, &c, 1);
		while (r < 0 && errno == EINTR);
		if (r <= 0)
			return NULL;		/* the request pipe is gone: cannot happen while diskd runs */
		if (jstate != 1)
			continue;
		jstate = 2;
		j = jb;
		run(&j);
		jb = j;
		jstate = 3;
		if (notify >= 0) {
			r = write(notify, &c, 1);	/* EAGAIN: the pipe is full, the main loop will see it anyway */
			(void)r;
		}
	}
}

int job_start(void)
{
	pthread_attr_t a;
	pthread_t t;
	int rq[2], r;

	if (pipe2(rq, O_CLOEXEC))
		return -1;
	req_r = rq[0];
	req_w = rq[1];
	pthread_attr_init(&a);
	pthread_attr_setguardsize(&a, 0);	/* no-MMU: guard + stack + TLS is one block: exactly WORKER_STACK */
	pthread_attr_setstacksize(&a, WORKER_STACK - 2048);
	r = pthread_create(&t, &a, worker, NULL);
	pthread_attr_destroy(&a);
	if (r)
		return -1;
	pthread_detach(t);
	return 0;
}

int job_submit(const struct job *j)
{
	char c = 'j';

	if (jstate != 0)
		return -1;
	jb = *j;
	jstate = 1;
	if (write(req_w, &c, 1) != 1) {
		jstate = 0;
		return -1;
	}
	return 0;
}

int job_take(struct job *out)
{
	if (jstate != 3)
		return 0;
	*out = jb;
	jstate = 0;
	return 1;
}
