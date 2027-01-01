/* initd: one small PID 1 instead of busybox init + watchdog + telnetd + a permanent login.
 *
 *  - boot sequence (PID 1 only; see rootfs/layout in docs/rootfs-layout.md):
 *      1. mount proc, sys, debugfs, devtmpfs, devpts; open /dev/watchdog (timeout 5 s)
 *      2. root switch (root_switch): the kernel mounted the squashfs partition "rootfs" as / (read-only, no initramfs);
 *         jffs2 partition "rootfs_data" on /overlay (if it does not mount: MEMERASE of the partition, mount again,
 *         else tmpfs), overlay on /newroot (lowerdir=/, upperdir=/overlay/upper), /proc /sys /dev /overlay moved into
 *         /newroot, pivot_root (squashfs -> /rom).  rootfs_data is found by NAME in /proc/mtd.
 *         Any failure: fail-open, stay on the read-only squashfs.
 *         Then /tmp, /run, /var/log: tmpfs (logs never go to flash).
 *         During the switch the watchdog timeout is ROOT_WDT_TIMEOUT (a first jffs2 mount or an erase can take seconds).
 *      3. lo up, hostname from /etc/hostname (the new root's copy)
 *      4. /etc/initd.conf (written with the defaults when it is missing); uart=0: the console goes blind
 *      5. kernel modules (modules_start): MODALIAS becomes the kernel's modprobe and uevent helper, then one MODALIAS
 *         run over the aliases of the devices already in /sys (a device that shows up later loads its module itself)
 *      5a. /etc/sysctl.conf (sysctl_load): "key = value" lines written to /proc/sys (a missing file: nothing)
 *      6. the startNN= commands in number order, one at a time; a command still running after CMD_WAIT_MS is killed
 *         (the watchdog is fed while waiting); its output goes to the log only when it fails
 *      7. the daemons listed in /etc/initd.conf, restarted when they die (not more often than every RESTART_MS)
 *  - SIGTERM / SIGUSR1 / SIGUSR2 (busybox reboot / halt / poweroff): the stopNN= commands in number order, stop the other
 *    programs, then the daemons in reverse order (SIGTERM, STOP_MS each: diskd, listed first, unmounts the disks last;
 *    pvrd writes its recording out on SIGTERM), kill what is left, sync, unmount what is under /mnt, reboot(2)
 *  - feeds /dev/watchdog from its main loop (reset when init stops feeding: WDT_TIMEOUT seconds)
 *  - logging: /dev/log (syslog datagrams), /dev/kmsg (kernel messages, new ones only; boot messages stay in dmesg) and
 *    the stdout/stderr of the daemons go to /var/log/messages; at LOG_MAX bytes it is renamed to messages.1 (the old
 *    messages.1 is removed), so at most 2 * LOG_MAX bytes of RAM
 *  - UART console (uart=1): prints a prompt, waits for a byte, then runs /bin/login on it; back to waiting after logout
 *  - telnet (telnetd=1): listens on port 23, runs "telnetd -i" with the connection as stdio only while a client is connected
 *
 * /etc/initd.conf: one daemon per line, "PATH [ARG...]"; empty lines and lines starting with # are ignored; at most
 * MAX_DAEMONS daemons.  Options are "key=value" lines: uart=0|1 (login prompt and console on ttyS0; 0: blind - kernel
 * console off, no output there; default 1), telnetd=0|1 (default 1), memlog=0|1|2 (see mem_stage), startNN=PATH [ARG...] / stopNN=PATH
 * [ARG...] (NN 1..MAX_CMD: a command run once at boot / at shutdown, in number order).  Arguments are split on blanks; "..."
 * keeps blanks, \" and \\ inside it.  No shell: PATH is executed directly (sh -c "..." for shell syntax).  Each
 * daemon's output is logged under its file name, a command's under startNN/stopNN.  The defaults: conf_default.
 * Only init and the listed daemons stay resident; busybox is in RAM only while a session is open (no-MMU: every process
 * has its own copy of the binary).  Everything runs in one poll() loop, children are started with vfork.
 * /etc/sysctl.conf: the format of procps sysctl -p: "key = value" (key with dots, net.ipv4.tcp_rmem, or slashes; the
 * value is written as it is, inner blanks kept: "4096 87380 262144"); # and ; start a comment line; a key starting
 * with '-' is not reported when it does not exist.  Each line that fails is logged under "sysctl".
 * INITD_TEST=1 (or a PID other than 1): no mounts, no modules, no watchdog, ports from INITD_TELNET_PORT; with
 * INITD_CONF=FILE its daemons and startNN/stopNN commands run (stop at SIGTERM, then exit); with INITD_SYSCTL=FILE
 * that file is applied under INITD_SYSCTL_DIR (default /proc/sys).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <linux/watchdog.h>
#include "../common/mounts.h"
#include <mtd/mtd-abi.h>
#include <dirent.h>
#include <sys/un.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define WDT_TIMEOUT	5		/* seconds until the hardware resets the box */
#define WDT_FEED_MS	1000
#define LOG_MAX		8192
#ifndef LOG_DIR
#define LOG_DIR		"/var/log"
#endif
#define LOG_FILE	LOG_DIR "/messages"
#define MAX_TELNET	2
#define MAX_DAEMONS	8
#define MAX_ARGS	16
#define MAX_CMD		99		/* startNN= / stopNN=: NN 1..MAX_CMD */
#define RESTART_MS	1000
#define BACKOFF_MAX_MS	60000		/* a daemon that keeps dying: restarted at most this rarely */
#define STABLE_MS	30000		/* a daemon that ran this long starts again from RESTART_MS */
#define STOP_MS		10000		/* shutting down: how long a program is given to end after SIGTERM */
#ifndef CONF_FILE
#define CONF_FILE	"/etc/initd.conf"
#define SYSCTL_FILE	"/etc/sysctl.conf"
#endif
#define UART		"/dev/ttyS0"
#define PROMPT		"\nPress any key to activate the console\n"	/* OPOST/ONLCR adds the \r */
#define CMD_WAIT_MS	5000		/* each startNN command: the watchdog is fed while waiting, at most this long */
#define MODULES_WAIT_MS	30000		/* the one modalias run over the devices already there (probes, firmware) */
#define STOP_WAIT_MS	5000		/* each stopNN command at shutdown */
#define ROOT_WDT_TIMEOUT 30		/* watchdog timeout during the root switch (jffs2 mount / MEMERASE may take seconds) */
#define MTD_LIST	"/proc/mtd"
#ifndef MODALIAS
#define MODALIAS	"/sbin/modalias"	/* userspace/modalias: next to initd */
#endif
#define NEWROOT		"/newroot"

static int test;
static struct termios tio_sane;			/* the UART settings before initd changed them: login gets these */
static int tio_have;
static pid_t pid_login, pid_tel[MAX_TELNET];
static int wdt = -1;
static int log_nofile;				/* set when /var/log is not a tmpfs: nothing is logged to flash */

static void feed(void)				/* keep the watchdog happy */
{
	if (wdt >= 0)
		write(wdt, "k", 1);
}

static void log_line(const char *tag, const char *msg, size_t n);	/* defined in the log section below */

/* lines that start with "root:" (the root switch) or "exec:" (a program that could not be started) also go to the kernel log: dmesg and the UART show them even when
   the switch failed: early on there is no /var/log at all (read-only squashfs), and the box may be off the network */
static void log_kernel(const char *s, size_t n)
{
	int fd;

	if ((strncmp(s, "root:", 5) && strncmp(s, "exec:", 5)) || (fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC)) < 0)
		return;
	char m[200];
	int k = snprintf(m, sizeof(m), "<3>initd: %.*s\n", (int)n, s);	/* <3> = KERN_ERR: on the console */

	if (write(fd, m, (size_t)(k < (int)sizeof(m) ? k : (int)sizeof(m) - 1)) < 0) {
		/* nothing else to report it to */
	}
	close(fd);
}

static void logm(const char *s)
{
	log_kernel(s, strlen(s));
	log_line("init", s, strlen(s));
}

/* "<what>: <strerror>" */
static void logerr(const char *what, int err)
{
	char m[160];
	size_t n = (size_t)snprintf(m, sizeof(m), "%s: %s", what, strerror(err));

	if (n >= sizeof(m))
		n = sizeof(m) - 1;
	log_kernel(m, n);
	log_line("init", m, n);
}

static long now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

/* run a program (vfork + exec); fd0/1/2 are dup'ed from 'io' when io >= 0, setsid + controlling tty when 'tty' */
static pid_t spawn(const char *path, char *const argv[], int io, int tty, int outfd)
{
	pid_t p = vfork();

	if (p)
		return p;
	setsid();
	signal(SIGPIPE, SIG_DFL);		/* init ignores it; an ignored signal stays ignored across exec */
	if (io >= 0) {
		dup2(io, 0); dup2(io, 1); dup2(io, 2);
		if (io > 2)
			close(io);
		if (tty)
			ioctl(0, TIOCSCTTY, 0);
	} else if (outfd >= 0) {		/* stdout and stderr into the log pipe */
		dup2(outfd, 1); dup2(outfd, 2);
		close(outfd);
	}
	execv(path, argv);
	_exit(127);
}


/* ---- log: one file, rotated at LOG_MAX ---- */
static int logfd = -1;
static size_t logsize;

static void log_open(void)
{
	struct stat st;

	if (log_nofile) {
		logfd = -1;
		return;
	}
	logfd = open(LOG_FILE, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	logsize = logfd >= 0 && !fstat(logfd, &st) ? (size_t)st.st_size : 0;
}

static void log_line(const char *tag, const char *msg, size_t n)
{
	char buf[640];
	struct timespec t;
	int k;

	while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r'))
		n--;
	if (!n)
		return;
	clock_gettime(CLOCK_MONOTONIC, &t);
	k = snprintf(buf, sizeof(buf) - 1, "[%5ld.%03ld] %s: %.*s\n", (long)t.tv_sec, t.tv_nsec / 1000000L, tag,
		     (int)(n > 500 ? 500 : n), msg);
	if (k <= 0)
		return;
	if (k > (int)sizeof(buf) - 1)
		k = (int)sizeof(buf) - 1;
	if (logfd < 0)
		log_open();
	if (logfd < 0)
		return;
	if (logsize + (size_t)k > LOG_MAX) {
		close(logfd);
		rename(LOG_FILE, LOG_FILE ".1");	/* replaces the previous messages.1 */
		log_open();
		if (logfd < 0)
			return;
	}
	if (write(logfd, buf, (size_t)k) == k)
		logsize += (size_t)k;
}
#define LOG_STR(tag, str)	log_line(tag, str, sizeof(str) - 1)	/* a string literal */

/* /dev/log: "<pri>tag[pid]: text" datagrams */
static void log_syslog(int fd)
{
	char b[600];
	ssize_t n;

	while ((n = recv(fd, b, sizeof(b) - 1, MSG_DONTWAIT)) > 0) {
		char *m = b, *e = b + n;
		const char *tag = "syslog";

		if (*m == '<') {
			while (m < e && *m != '>')
				m++;
			if (m < e)
				m++;
		}
		b[n] = 0;
		log_line(tag, m, (size_t)(e - m));
	}
}

/* /dev/kmsg: one record per read: "pri,seq,usec,flags;text\n" (+ continuation lines starting with a space) */
static void log_kmsg(int fd)
{
	char b[1024];
	ssize_t n;

	while ((n = read(fd, b, sizeof(b) - 1)) != 0) {
		char *m, *nl;

		if (n < 0) {
			if (errno == EPIPE)		/* records were overwritten before we read them */
				continue;
			break;			/* EAGAIN: nothing more */
		}
		b[n] = 0;
		m = strchr(b, ';');
		if (!m)
			continue;
		m++;
		nl = strchr(m, '\n');
		log_line("kernel", m, nl ? (size_t)(nl - m) : strlen(m));
	}
}

/* ---- daemons from the configuration file ---- */
struct daemon {
	char line[256];
	char *argv[MAX_ARGS + 1];
	const char *tag;
	pid_t pid;
	long retry;			/* when it may be started (again) */
	long started;			/* when it was last started; 0: never */
	long backoff;			/* the wait before the next restart */
	int due;			/* it ended and retry is set */
	int pipe[2];
	char acc[512];
	size_t have;
};
static struct daemon dm[MAX_DAEMONS];
static int ndm;
static int telnet_port = 23;			/* 0: no telnet listener (telnetd=0 in the configuration file) */
static int memlog;				/* 1, 2: see mem_stage() */
static int uart_on = 1;				/* 0: no login prompt on the UART (uart=0) */
static char *cmds[2][MAX_CMD + 1];		/* [0] startNN, [1] stopNN: the text after '=' (heap) */

/* split a line in place into av[] (at most max, NULL terminated): blanks separate, "..." keeps blanks, \" and \\
   inside quotes; the number of arguments */
static int split_args(char *s, char **av, int max)
{
	int n = 0;

	for (;;) {
		char *o;

		s += strspn(s, " \t");
		if (!*s || n == max)
			break;
		av[n++] = o = s;
		while (*s && *s != ' ' && *s != '\t') {
			if (*s != '"') {
				*o++ = *s++;
				continue;
			}
			for (s++; *s && *s != '"'; *o++ = *s++)
				if (*s == '\\' && (s[1] == '"' || s[1] == '\\'))
					s++;
			if (*s)
				s++;
		}
		if (*s)
			s++;
		*o = 0;
	}
	av[n] = NULL;
	return n;
}

/* an option line "key=value" of the configuration file: 1 taken (or rejected with a message), 0 not an option */
static int conf_option(const char *p)
{
	const char *v = strchr(p, '=');
	size_t k;
	int on = -1;

	if (!v || (strchr(p, '/') && strchr(p, '/') < v))
		return 0;			/* a daemon: "PATH [ARG...]" */
	for (k = (size_t)(v - p); k && (p[k - 1] == ' ' || p[k - 1] == '\t'); k--)
		;				/* "key = value" too */
	v += 1 + strspn(v + 1, " \t");
	for (int w = 0; w < 2; w++) {			/* startNN= / stopNN= */
		size_t kl = w ? 4 : 5;
		char m[96], *e;
		long nn;

		if (k <= kl || strncmp(p, w ? "stop" : "start", kl) || p[kl] < '0' || p[kl] > '9')
			continue;
		nn = strtol(p + kl, &e, 10);
		if (e != p + k || nn < 1 || nn > MAX_CMD || !*v) {
			snprintf(m, sizeof(m), "initd.conf: %.*s: start1..%d=PATH [ARG...] expected: ignored",
				 (int)(k < 20 ? k : 20), p, MAX_CMD);
			logm(m);
		} else {
			if (cmds[w][nn]) {
				snprintf(m, sizeof(m), "initd.conf: %.*s given twice: the last one counts", (int)k, p);
				logm(m);
				free(cmds[w][nn]);
			}
			cmds[w][nn] = strdup(v);
		}
		return 1;
	}
	if ((*v == '0' || *v == '1') && !v[1 + strspn(v + 1, " \t")])
		on = *v == '1';
	if (on >= 0 && k == 4 && !strncmp(p, "uart", 4))
		uart_on = on;
	else if (on >= 0 && k == 7 && !strncmp(p, "telnetd", 7))
		telnet_port = on ? 23 : 0;
	else if (k == 6 && !strncmp(p, "memlog", 6) && *v >= '0' && *v <= '2' && !v[1 + strspn(v + 1, " \t")])
		memlog = *v - '0';
	else
		logm("initd.conf: unknown option (uart=0|1, telnetd=0|1, memlog=0|1|2, startNN=, stopNN=): ignored");
	return 1;
}

/*
 * memlog=1: how the kernel's free memory is cut up, in the log after each step of the boot; memlog=2: also what
 * dropping the page cache (1) and the dentries and inodes too (3) gives there.  To look into a boot, not to stay on.
 */
static char mem_first[200];			/* as the kernel handed over */

static size_t mem_look(char *out, size_t size)
{
	static char b[600];
	int fd = open("/proc/buddyinfo", O_RDONLY | O_CLOEXEC);
	ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof(b) - 1);
	unsigned long kib = 0, largest = 0;
	size_t at = 0;
	char *p = b;

	if (fd >= 0)
		close(fd);
	b[n > 0 ? n : 0] = 0;
	out[0] = 0;
	while ((p = strstr(p, "zone")) && at + 1 < size) {	/* "Node 0, zone   Normal     25     20 ..." */
		int len;

		p += 4 + strspn(p + 4, " ");
		len = (int)strcspn(p, " ");
		at += (size_t)snprintf(out + at, size - at, "%.*s", len, p);
		p += len;
		for (unsigned int order = 0; *p && *p != '\n' && at + 1 < size; order++) {
			unsigned long c = strtoul(p, &p, 10);

			kib += c * 4 << order;
			if (c && 4ul << order > largest)
				largest = 4ul << order;
			at += (size_t)snprintf(out + at, size - at, " %lu", c);
			p += strspn(p, " ");
		}
		if (at + 1 < size)
			at += (size_t)snprintf(out + at, size - at, "; ");
	}
	if (at + 1 < size)
		at += (size_t)snprintf(out + at, size - at, "free %lu KiB, largest %lu", kib, largest);
	return at < size ? at : size - 1;
}

static void mem_say(const char *stage, const char *what)
{
	char m[300];
	size_t n = (size_t)snprintf(m, sizeof(m), "%s%s: ", stage, what);

	log_line("mem", m, n + mem_look(m + n, sizeof(m) - n));
}

static void mem_stage(const char *stage)
{
	if (!memlog)
		return;
	mem_say(stage, "");
	for (int k = 1; memlog == 2 && k <= 3; k += 2) {
		int fd = open("/proc/sys/vm/drop_caches", O_WRONLY | O_CLOEXEC);

		if (fd < 0)
			return;
		if (write(fd, k == 1 ? "1" : "3", 1) == 1)
			mem_say(stage, k == 1 ? ", dropped 1" : ", dropped 3");
		close(fd);
	}
}

/* when the daemons have been started: a few looks more */
static void mem_later(long since)
{
	static const struct { int s; const char *name; } at[] = {
		{ 2, "2 s later" }, { 10, "10 s later" }, { 30, "30 s later" }, { 90, "90 s later" } };
	static unsigned int next;

	if (memlog && next < sizeof(at) / sizeof(at[0]) && since >= at[next].s * 1000L)
		mem_stage(at[next++].name);
}

/* /etc/initd.conf as written when there is none (the schema is in the file) */
static const char conf_default[] =
	"# initd: what runs all the time.  Read at boot (reboot after a change; SIGHUP: telnetd= again).\n"
	"# A missing file is written again with these defaults.\n"
	"#\n"
	"# Options (key=value):\n"
	"#   uart=1     login prompt and console on the UART (ttyS0, 115200 8E1); 0 = blind: after this file is read no\n"
	"#              prompt, no kernel messages, no script output there (the log still has everything)\n"
	"#   telnetd=1  telnet on port 23 (login root); 0 = none\n"
	"#   startNN=PATH [ARG...]  run once at boot, after the kernel modules and before the daemons (NN 1..99, in\n"
	"#              number order, one at a time, killed after 5 s); stopNN=... the same at shutdown (5 s each).\n"
	"#              Its output is logged only when it fails (exit status other than 0, or killed)\n"
	"# Daemons, one per line: PATH [ARG...].  initd restarts a daemon that exits (at most every second).\n"
	"# Arguments: split on blanks; \"...\" keeps blanks (\\\" and \\\\ inside).  No shell: sh -c \"...\" for redirections.\n"
	"# Output (stdout/stderr) goes to /var/log/messages under the program's name or startNN/stopNN.\n"
	"# Kernel modules: loaded by the device that needs them (modalias), nothing to list here.\n"
	"uart=1\n"
	"telnetd=1\n"
	"/sbin/networkd\n"
	"/sbin/diskd\n"
	"/sbin/aliplayerd\n"
	"/bin/application\n"
	"# WireGuard from the overlay (extras/wireguard):\n"
	"#start10=/sbin/modalias wireguard\n"
	"#start11=/bin/wgctl up wg0\n"
	"#stop10=/bin/wgctl down wg0\n";

static void conf_load(const char *path)
{
	FILE *f = fopen(path, "r");
	char l[256];

	if (!f && errno == ENOENT && !test) {		/* none: the defaults, written down for the next boot */
		int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);

		if (fd >= 0) {
			if (write(fd, conf_default, sizeof(conf_default) - 1) != (ssize_t)sizeof(conf_default) - 1)
				logerr(path, errno);
			fsync(fd);
			close(fd);
			logm("initd.conf: none, the defaults written");
		}
		f = fopen(path, "r");
	}

	if (f) {
		while (ndm < MAX_DAEMONS && fgets(l, sizeof(l), f)) {
			struct daemon *d = &dm[ndm];
			char *p;

			if (!strchr(l, '\n') && !feof(f)) {	/* longer than the buffer: the line is skipped whole */
				int c;

				while ((c = getc(f)) != EOF && c != '\n')
					;
				LOG_STR("init", "initd.conf: a line longer than 255 bytes ignored");
				continue;
			}
			l[strcspn(l, "\r\n")] = 0;
			p = l + strspn(l, " \t");
			if (!*p || *p == '#')
				continue;
			if (conf_option(p))
				continue;
			strcpy(d->line, p);
			if (!split_args(d->line, d->argv, MAX_ARGS))
				continue;
			d->tag = strrchr(d->argv[0], '/') ? strrchr(d->argv[0], '/') + 1 : d->argv[0];
			ndm++;
		}
		fclose(f);
	} else {
		strcpy(dm[0].line, "/sbin/networkd");		/* no file (and none could be written): the network at least */
		dm[0].argv[0] = dm[0].line;
		dm[0].tag = "networkd";
		ndm = 1;
	}
	for (int i = 0; i < ndm; i++)
		if (pipe2(dm[i].pipe, O_NONBLOCK | O_CLOEXEC))
			dm[i].pipe[0] = dm[i].pipe[1] = -1;
}

/* stdout/stderr of a daemon, line by line */
static void log_pipe(struct daemon *d)
{
	ssize_t n;

	while ((n = read(d->pipe[0], d->acc + d->have, sizeof(d->acc) - d->have)) > 0) {
		char *p = d->acc, *nl;

		d->have += (size_t)n;
		while ((nl = memchr(p, '\n', d->have - (size_t)(p - d->acc)))) {
			log_line(d->tag, p, (size_t)(nl - p));
			p = nl + 1;
		}
		d->have -= (size_t)(p - d->acc);
		memmove(d->acc, p, d->have);
		if (d->have == sizeof(d->acc)) {		/* a line without end: flush it */
			log_line(d->tag, d->acc, d->have);
			d->have = 0;
		}
	}
}

static void daemons_run(long t)
{
	for (int i = 0; i < ndm; i++) {
		struct daemon *d = &dm[i];

		if (d->pid)
			continue;
		if (d->started && !d->due) {
			/* it ended: soon if it had run a while, else twice the last wait (a daemon that dies at once
			   is not reloaded every second: on no-MMU each start takes one contiguous block for the binary) */
			if (t - d->started >= STABLE_MS || !d->backoff)
				d->backoff = RESTART_MS;
			else if ((d->backoff *= 2) > BACKOFF_MAX_MS)
				d->backoff = BACKOFF_MAX_MS;
			d->retry = d->started + RESTART_MS > t + d->backoff ? d->started + RESTART_MS : t + d->backoff;
			d->due = 1;
		}
		if (t < d->retry)
			continue;
		if (d->started) {
			char m[96];
			size_t n = (size_t)snprintf(m, sizeof(m), "restarting %s (waited %ld ms)", d->tag, d->backoff);

			log_line("init", m, n < sizeof(m) ? n : sizeof(m) - 1);
		}
		d->pid = spawn(d->argv[0], d->argv, -1, 0, d->pipe[1]);
		if (d->pid < 0)				/* vfork failed (no memory): tried again, with the back-off */
			d->pid = 0;
		if (!d->started)
			mem_stage(d->tag);
		d->started = t ? t : 1;
		d->due = 0;
	}
}

static int log_socket(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = "/dev/log" };
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	unlink(a.sun_path);
	if (bind(fd, (struct sockaddr *)&a, sizeof(a))) {
		close(fd);
		return -1;
	}
	chmod(a.sun_path, 0666);
	return fd;
}

/* loopback: 127.0.0.1/8 up (the kernel adds the route) */
static void lo_up(void)
{
	struct ifreq r = { .ifr_name = "lo" };
	struct sockaddr_in *a = (struct sockaddr_in *)&r.ifr_addr;
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return;
	a->sin_family = AF_INET;
	a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	ioctl(fd, SIOCSIFADDR, &r);
	a->sin_addr.s_addr = htonl(0xFF000000);
	ioctl(fd, SIOCSIFNETMASK, &r);
	if (!ioctl(fd, SIOCGIFFLAGS, &r)) {
		r.ifr_flags |= IFF_UP | IFF_RUNNING;
		ioctl(fd, SIOCSIFFLAGS, &r);
	}
	close(fd);
}

/* watchdog timeout in seconds; the feed is sent at once (a longer timeout takes effect for the next feed window) */
static void wdt_timeout(int sec)
{
	int t = sec;

	if (wdt < 0)
		return;
	if (ioctl(wdt, WDIOC_SETTIMEOUT, &t))
		logerr("watchdog: cannot set timeout", errno);
	feed();
}

/* partition "name" in /proc/mtd ("mtdN: SIZE ERASESIZE \"name\"", hex): 0 when found */
static int mtd_find(const char *path, const char *name, int *num, unsigned long *size, unsigned long *esize)
{
	FILE *f = fopen(path, "r");
	char l[160];
	int found = 0;

	if (!f)
		return -1;
	while (!found && fgets(l, sizeof(l), f)) {
		char *e, *q;
		unsigned long n, sz, es;

		/* no sscanf: it would link the whole floating point scanner (17 KB) into PID 1 */
		if (strncmp(l, "mtd", 3))
			continue;
		n = strtoul(l + 3, &e, 10);
		if (e == l + 3 || *e != ':')
			continue;
		sz = strtoul(e + 1, &e, 16);
		es = strtoul(e, &e, 16);
		q = strchr(e, '"');
		if (!q)
			continue;
		q++;
		if (strncmp(q, name, strlen(name)) || q[strlen(name)] != '"')
			continue;
		*num = (int)n;
		*size = sz;
		*esize = es;
		found = 1;
	}
	fclose(f);
	return found ? 0 : -1;
}

/* MEMERASE of every erase block of /dev/mtdN (the whole partition), the watchdog is fed before each block */
static int mtd_erase_all(int num)
{
	char dev[32];
	struct mtd_info_user mi;
	int fd, ok = 0;

	snprintf(dev, sizeof(dev), "/dev/mtd%d", num);
	fd = open(dev, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		logerr(dev, errno);
		return -1;
	}
	if (ioctl(fd, MEMGETINFO, &mi)) {
		logerr("MEMGETINFO", errno);
	} else if (!mi.erasesize) {
		logm("MEMGETINFO: erasesize 0");
	} else {
		ok = 1;
		for (unsigned long off = 0; ok && off + mi.erasesize <= mi.size; off += mi.erasesize) {
			struct erase_info_user e = { .start = (__u32)off, .length = mi.erasesize };

			feed();
			if (ioctl(fd, MEMERASE, &e)) {
				char m[96];

				snprintf(m, sizeof(m), "MEMERASE at 0x%lx", off);
				logerr(m, errno);
				ok = 0;
			}
		}
		feed();
	}
	close(fd);
	return ok ? 0 : -1;
}

/* put /proc /sys /dev /overlay into the new root (MS_MOVE); undo on a failure */
static const char *const moved_dirs[] = { "/proc", "/sys", "/dev", "/overlay" };
#define NMOVED	((int)(sizeof(moved_dirs) / sizeof(moved_dirs[0])))

static void move_back(int n)				/* the first n moves in reverse order */
{
	for (int i = n - 1; i >= 0; i--) {
		char dst[64];

		snprintf(dst, sizeof(dst), "%s%s", NEWROOT, moved_dirs[i]);
		if (mount(dst, moved_dirs[i], NULL, MS_MOVE, NULL))
			logerr("undo MS_MOVE", errno);
	}
}

/* The root switch.  The kernel mounted the squashfs ("rootfs", root=/dev/mtdblockN, read-only) as /; on top of it:
 * jffs2 "rootfs_data" on /overlay, overlay on /newroot (lowerdir=/), /proc /sys /dev /overlay moved in, pivot_root:
 * the overlay is /, the squashfs /rom.  1 when the overlay is the root now, 0 when still on the bare squashfs (fail-open:
 * read-only system, a log line says why).  All directories used here exist in the squashfs (rootfs/skeleton). */
/* jffs2 on /overlay.  0, or the errno of the last of three tries: right after the start a failure may pass */
static int data_mount(void)
{
	int e = 0;

	for (int i = 0; i < 3; i++) {
		if (!mount("mtd:rootfs_data", "/overlay", "jffs2", 0, NULL))
			return 0;
		e = errno;
		logerr("root: jffs2 mount", e);
		feed();
		usleep(200000);
	}
	return e;
}

static int root_switch(void)
{
	int dn = -1, jffs2 = 0, nmoved = 0, e = 0;
	unsigned long dsz, desz;
	char dir[32];

	if (mtd_find(MTD_LIST, "rootfs_data", &dn, &dsz, &desz))
		logm("root: no partition \"rootfs_data\": overlay upper on tmpfs");
	if (dn >= 0 && (e = data_mount()) && e != EIO && e != EINVAL) {
		/* no memory, busy, no driver...: says nothing about what the partition holds, so the settings stay */
		logm("root: rootfs_data left as it is: tmpfs for /overlay until the next start");
	} else if (dn >= 0 && e) {
		logm("root: rootfs_data holds no jffs2 that can be read: erasing it and mounting again");
		if (mtd_erase_all(dn))
			logm("root: erase of rootfs_data failed: tmpfs for /overlay");
		else if (mount("mtd:rootfs_data", "/overlay", "jffs2", 0, NULL))
			logerr("root: jffs2 mount after erase", errno);
		else
			jffs2 = 1;
	} else if (dn >= 0) {
		jffs2 = 1;
	}
	feed();
	if (!jffs2 && mount("tmpfs", "/overlay", "tmpfs", 0, "mode=0755")) {
		logerr("root: tmpfs for /overlay", errno);
		return 0;
	}
	if (!jffs2)
		logm("root: /overlay is tmpfs: changes are lost at reboot");

	if (mkdir("/overlay/upper", 0755) && errno != EEXIST) {
		logerr("root: /overlay/upper", errno);
		goto fail_mounts;
	}
	if (mkdir("/overlay/work", 0755) && errno != EEXIST) {
		logerr("root: /overlay/work", errno);
		goto fail_mounts;
	}
	if (mount("overlay", NEWROOT, "overlay", 0, "lowerdir=/,upperdir=/overlay/upper,workdir=/overlay/work")) {
		logerr("root: overlay mount", errno);
		goto fail_mounts;
	}
	feed();

	for (int i = 0; i < NMOVED; i++) {
		snprintf(dir, sizeof(dir), "%s%s", NEWROOT, moved_dirs[i]);
		if (mount(moved_dirs[i], dir, NULL, MS_MOVE, NULL)) {
			logerr("root: MS_MOVE", errno);
			move_back(nmoved);
			goto fail_overlay;
		}
		nmoved++;
	}
	feed();

	/* pivot_root changes the root of every process that had the old one, the kernel threads too (usermode helpers
	   such as the hotplug /sbin/modalias then run in the overlay) */
	if (chdir(NEWROOT) || syscall(SYS_pivot_root, ".", "rom") || chdir("/")) {
		logerr("root: pivot_root", errno);
		chdir("/");
		move_back(nmoved);
		goto fail_overlay;
	}
	return 1;

fail_overlay:
	umount2(NEWROOT, MNT_DETACH);
fail_mounts:
	umount("/overlay");				/* rootfs_data or the tmpfs */
	return 0;
}

/* run a program, wait for it (at most ms; then its process group is killed), the watchdog fed meanwhile.  Its output is
   kept (the first OUT_KEEP bytes) and goes to the log under tag (and to the UART with uart=1) only when it fails: an
   exit status other than 0, or killed */
#define OUT_KEEP	2048

static void out_take(int fd, char *buf, size_t *have)
{
	char b[256];
	ssize_t r;

	while ((r = read(fd, b, sizeof(b))) > 0)
		if (*have < OUT_KEEP) {
			size_t k = (size_t)r < OUT_KEEP - *have ? (size_t)r : OUT_KEEP - *have;

			memcpy(buf + *have, b, k);
			*have += k;
		}
}

static void out_log(const char *tag, const char *buf, size_t have)
{
	const char *p = buf, *e = buf + have;

	if (uart_on && !test)
		write(1, buf, have);
	while (p < e) {
		const char *nl = memchr(p, '\n', (size_t)(e - p));
		size_t n = (size_t)((nl ? nl : e) - p);

		if (n)
			log_line(tag, p, n);
		p += n + (nl != NULL);
	}
}

static int run_wait(const char *tag, char *const av[], long ms)
{
	char out[OUT_KEEP], m[160];
	size_t have = 0;
	int pp[2], st = 0, r = 0, bad;
	pid_t p;
	long end;

	if (pipe2(pp, O_CLOEXEC | O_NONBLOCK))
		pp[0] = pp[1] = -1;
	p = spawn(av[0], av, -1, 0, pp[1]);
	if (pp[1] >= 0)
		close(pp[1]);
	if (p < 0) {
		logerr(av[0], errno);
		if (pp[0] >= 0)
			close(pp[0]);
		return -1;
	}
	end = now_ms() + ms;
	while ((r = waitpid(p, &st, WNOHANG)) == 0 && now_ms() < end) {
		feed();					/* module loading must not run into the watchdog timeout */
		if (pp[0] >= 0)
			out_take(pp[0], out, &have);
		usleep(50000);
	}
	if (pp[0] >= 0)
		out_take(pp[0], out, &have);
	if (r == 0) {
		log_line("init", m, (size_t)snprintf(m, sizeof(m), "%s: still running after %ld ms, killed", tag, ms));
		kill(-p, SIGKILL);			/* spawn() made it a session leader: its group */
		waitpid(p, NULL, 0);
	}
	bad = r == 0 || !WIFEXITED(st) || WEXITSTATUS(st);
	if (bad && r != 0)
		log_line("init", m, (size_t)snprintf(m, sizeof(m), "%s: failed (%s %d)", tag,
						     WIFEXITED(st) ? "exit status" : "signal",
						     WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st)));
	if (bad && have)
		out_log(tag, out, have);
	if (pp[0] >= 0)
		close(pp[0]);
	return bad;
}

/* the startNN (w 0) or stopNN (w 1) commands of initd.conf in number order */
static void run_cmds(int w)
{
	for (int nn = 1; nn <= MAX_CMD; nn++) {
		char line[256], tag[8], *av[MAX_ARGS + 1];

		if (!cmds[w][nn])
			continue;
		snprintf(line, sizeof(line), "%s", cmds[w][nn]);
		snprintf(tag, sizeof(tag), "%s%02d", w ? "stop" : "start", nn);
		if (split_args(line, av, MAX_ARGS))
			run_wait(tag, av, w ? STOP_WAIT_MS : CMD_WAIT_MS);
	}
}

/* ---- kernel modules: MODALIAS is the kernel's modprobe and uevent helper; devices already there ---- */
static void put_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0 || write(fd, s, strlen(s)) < 0)
		logerr(path, errno);
	if (fd >= 0)
		close(fd);
}

/* ---- /etc/sysctl.conf ---- */
static void sysctl_load(const char *path, const char *dir)
{
	FILE *f = fopen(path, "r");
	char l[256], p[192], msg[320];
	int ok = 0, bad = 0;

	if (!f) {
		if (errno != ENOENT)
			logerr(path, errno);
		return;
	}
	while (fgets(l, sizeof(l), f)) {
		char *k, *v, *e, *c;
		int quiet = 0, fd, err = 0;
		size_t n;

		if (!strchr(l, '\n') && !feof(f)) {	/* longer than the buffer: skipped whole */
			int ch;

			while ((ch = getc(f)) != EOF && ch != '\n')
				;
			LOG_STR("sysctl", "a line longer than 255 bytes ignored");
			bad++;
			continue;
		}
		l[strcspn(l, "\r\n")] = 0;
		k = l + strspn(l, " \t");
		if (!*k || *k == '#' || *k == ';')
			continue;
		if (*k == '-') {
			quiet = 1;
			k++;
		}
		e = strchr(k, '=');
		if (!e) {
			snprintf(msg, sizeof(msg), "no '=': %s", k);
			log_line("sysctl", msg, strlen(msg));
			bad++;
			continue;
		}
		v = e + 1;
		while (e > k && (e[-1] == ' ' || e[-1] == '\t'))
			e--;
		*e = 0;
		v += strspn(v, " \t");
		n = strlen(v);
		while (n && (v[n - 1] == ' ' || v[n - 1] == '\t'))
			v[--n] = 0;
		if (!*k || strstr(k, "..") || snprintf(p, sizeof(p), "%s/%s", dir, k) >= (int)sizeof(p)) {
			snprintf(msg, sizeof(msg), "bad key: %s", k);
			log_line("sysctl", msg, strlen(msg));
			bad++;
			continue;
		}
		if (!strchr(k, '/'))			/* net.ipv4.x -> net/ipv4/x; a key with slashes keeps its dots */
			for (c = p + strlen(dir) + 1; *c; c++)
				if (*c == '.')
					*c = '/';
		v[n++] = '\n';				/* the NUL's place: l has room (n < 255) */
		fd = open(p, O_WRONLY | O_CLOEXEC);
		if (fd < 0 || write(fd, v, n) != (ssize_t)n)
			err = errno ? errno : EIO;
		if (fd >= 0)
			close(fd);
		v[--n] = 0;
		if (!err) {
			ok++;
			continue;
		}
		if (quiet && err == ENOENT)
			continue;
		bad++;
		snprintf(msg, sizeof(msg), "%s = %s: %s", k, v, strerror(err));
		log_line("sysctl", msg, strlen(msg));
	}
	fclose(f);
	snprintf(msg, sizeof(msg), "%s: %d set, %d failed", path, ok, bad);
	log_line("sysctl", msg, strlen(msg));
}

struct aliases {
	char *buf;					/* unique aliases, NUL separated */
	size_t len, cap;
	int n;
};

/* every "modalias" file under /sys/devices (real directories only: the symlinks lead back into the tree) */
static void sys_walk(char *path, size_t pl, struct aliases *a, int depth)
{
	DIR *d = opendir(path);
	struct dirent *e;

	if (!d)
		return;
	while ((e = readdir(d))) {
		size_t nl = strlen(e->d_name);

		if (e->d_name[0] == '.' || pl + nl + 2 > PATH_MAX)
			continue;
		path[pl] = '/';
		memcpy(path + pl + 1, e->d_name, nl + 1);
		if (e->d_type == DT_DIR && depth < 16) {
			sys_walk(path, pl + 1 + nl, a, depth + 1);
		} else if (e->d_type == DT_REG && !strcmp(e->d_name, "modalias")) {
			char v[256];
			int fd = open(path, O_RDONLY | O_CLOEXEC);
			ssize_t r = fd >= 0 ? read(fd, v, sizeof(v) - 1) : -1;

			if (fd >= 0)
				close(fd);
			if (r > 0) {
				size_t k, off = 0;

				v[r] = 0;
				k = strcspn(v, "\n");
				v[k] = 0;
				while (off < a->len && strcmp(a->buf + off, v))
					off += strlen(a->buf + off) + 1;
				if (k && off >= a->len && a->n < 64) {
					if (a->len + k + 1 > a->cap) {
						char *nb = realloc(a->buf, a->cap + 4096);

						if (!nb)
							continue;
						a->buf = nb;
						a->cap += 4096;
					}
					memcpy(a->buf + a->len, v, k + 1);
					a->len += k + 1;
					a->n++;
				}
			}
		}
	}
	path[pl] = 0;
	closedir(d);
}

static void modules_start(void)
{
	put_file("/proc/sys/kernel/modprobe", MODALIAS);
	put_file("/proc/sys/kernel/hotplug", MODALIAS);
	{
		char path[PATH_MAX] = "/sys/devices";
		struct aliases a = { 0 };

		sys_walk(path, strlen(path), &a, 0);
		if (a.n) {				/* one run with every alias (at most 64): modalias ALIAS... */
			char **v = calloc((size_t)a.n + 2, sizeof(*v));
			size_t off = 0;

			if (v) {
				v[0] = MODALIAS;
				for (int i = 1; i <= a.n; i++, off += strlen(a.buf + off) + 1)
					v[i] = a.buf + off;
				run_wait("modules", v, MODULES_WAIT_MS);
				free(v);
			}
		}
		free(a.buf);
	}
}

/* uart=0: nothing more on the UART - the kernel console off (only panics still get through), stdio to /dev/null */
static void blind(void)
{
	int fd = open("/dev/null", O_RDWR | O_CLOEXEC);

	log_line("init", "uart=0: console off", 20);
	klogctl(6, NULL, 0);			/* SYSLOG_ACTION_CONSOLE_OFF */
	if (fd >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
		close(fd);
	}
}

static void sys_start(void)
{
	int rooted;

	mount("proc", "/proc", "proc", 0, NULL);
	mem_look(mem_first, sizeof(mem_first));
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mkdir("/dev/pts", 0755);			/* on the devtmpfs; the rest exists in the read-only squashfs */
	mount("devpts", "/dev/pts", "devpts", 0, NULL);
	wdt = open("/dev/watchdog", O_WRONLY | O_CLOEXEC);
	if (wdt >= 0) {
		int t = WDT_TIMEOUT;

		ioctl(wdt, WDIOC_SETTIMEOUT, &t);
		feed();
	}
	wdt_timeout(ROOT_WDT_TIMEOUT);
	rooted = root_switch();
	wdt_timeout(WDT_TIMEOUT);
	/* RAM for what changes at run time, on the overlay or (fail-open) on the read-only squashfs: logs never go to
	   flash.  /var/log first, before anything is logged in the new root. */
	if (logfd >= 0) {
		close(logfd);
		logfd = -1;
	}
	if (mount("tmpfs", "/var/log", "tmpfs", 0, "mode=0755")) {
		log_nofile = 1;				/* set first: no logging at all rather than logging to flash */
		logerr("root: tmpfs /var/log", errno);
	}
	if (mount("tmpfs", "/tmp", "tmpfs", 0, "mode=1777"))
		logerr("root: tmpfs /tmp", errno);
	if (mount("tmpfs", "/run", "tmpfs", 0, "mode=0755"))
		logerr("root: tmpfs /run", errno);
	logm(rooted ? "root: running from the overlay (rootfs + rootfs_data)"
		    : "root: running from the read-only rootfs (no overlay)");
	lo_up();
	{
		FILE *f = fopen("/etc/hostname", "r");
		char h[64] = "";

		if (f) {
			if (fgets(h, sizeof(h), f)) {
				h[strcspn(h, "\r\n")] = 0;
				sethostname(h, strlen(h));
			}
			fclose(f);
		}
	}
}

static int uart_open(void)
{
	struct termios t;
	int fd = open(UART, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return -1;
	if (!tcgetattr(fd, &t)) {
		if (!tio_have) {
			tio_sane = t;
			tio_have = 1;
		}
		t.c_lflag &= ~(unsigned)(ICANON | ECHO);	/* any key, not a line */
		t.c_cc[VMIN] = 1;
		t.c_cc[VTIME] = 0;
		tcsetattr(fd, TCSANOW, &t);
	}
	return fd;
}

static int listen_tcp(int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((unsigned short)port) };
	int one = 1, fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 2)) {
		close(fd);
		return -1;
	}
	return fd;
}

static volatile sig_atomic_t want_cmd;		/* RB_AUTOBOOT, RB_HALT_SYSTEM, RB_POWER_OFF from busybox reboot/halt/poweroff */

static volatile sig_atomic_t want_reload;	/* SIGHUP: telnetd= has been changed (the application's settings) */

static void on_hup(int sig)
{
	(void)sig;
	want_reload = 1;
}

/* only telnetd=: everything else in the file is for the boot */
static void reload_telnet(const char *path)
{
	char line[256];
	FILE *f = fopen(path, "re");

	if (!f)
		return;
	telnet_port = 23;
	while (fgets(line, sizeof(line), f)) {
		const char *p = line + strspn(line, " \t");

		if (strncmp(p, "telnetd", 7))
			continue;
		p += 7 + strspn(p + 7, " \t");
		if (*p != '=')
			continue;
		p += 1 + strspn(p + 1, " \t");	/* blanks allowed as at boot */
		if (*p == '0' || *p == '1')
			telnet_port = *p == '1' ? 23 : 0;
	}
	fclose(f);
}

static void on_term(int sig)
{
	want_cmd = sig == SIGTERM ? RB_AUTOBOOT : sig == SIGUSR1 ? RB_HALT_SYSTEM : RB_POWER_OFF;
}

static void reap(void);

static void wdt_feed(void)
{
	if (wdt >= 0)
		write(wdt, "k", 1);
}

static int is_daemon(pid_t p)
{
	for (int i = 0; i < ndm; i++)
		if (dm[i].pid == p)
			return 1;
	return 0;
}

/* wait up to ms for the n processes to end (our children are reaped meanwhile); the watchdog is fed */
static void wait_gone(const pid_t *pids, int n, int ms)
{
	for (int t = 0; t < ms; t += 100) {
		int left = 0;

		reap();
		for (int i = 0; i < n; i++)
			if (pids[i] > 0 && kill(pids[i], 0) == 0)
				left++;
		if (!left)
			return;
		wdt_feed();
		usleep(100000);
	}
}

/* SIGTERM to every user process that is not one of the configured daemons (pvrd started by hand, shells, telnet
   sessions...): they go first, while the daemons they may use (diskd: the disks they write to) still run.  Kernel
   threads (no command line) are skipped. */
static void stop_others(void)
{
	static char buf[2048];			/* getdents64 records (no opendir: no DIR from the heap) */
	pid_t pids[128];
	int n = 0, d = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	long got;

	if (d < 0)
		return;
	while ((got = syscall(SYS_getdents64, d, buf, sizeof(buf))) > 0)
		for (long at = 0; at < got && n < (int)(sizeof(pids) / sizeof(pids[0]));) {
			struct dirent *e = (struct dirent *)(buf + at);	/* musl: the getdents64 layout */
			char path[32], c;
			pid_t p = (pid_t)atoi(e->d_name);
			size_t k = strlen(e->d_name);
			int fd;

			at += e->d_reclen;
			if (p <= 1 || p == getpid() || is_daemon(p) || k > 10)
				continue;
			memcpy(path, "/proc/", 6);		/* /proc/<pid>/cmdline */
			memcpy(path + 6, e->d_name, k);
			memcpy(path + 6 + k, "/cmdline", 9);
			fd = open(path, O_RDONLY | O_CLOEXEC);
			if (fd < 0)
				continue;
			if (read(fd, &c, 1) == 1 && kill(p, SIGTERM) == 0)
				pids[n++] = p;
			close(fd);
		}
	close(d);
	wait_gone(pids, n, STOP_MS);
}

/* what is still mounted under /mnt (diskd was killed, or something mounted by hand): unmounted; if busy made
   read-only (a clean file system), else detached */
static void umount_mnt(void)
{
	static char buf[4096];
	char mp[256];

	mounts_read(buf, sizeof(buf));
	for (const char *l = buf; *l; l += strcspn(l, "\n") + (l[strcspn(l, "\n")] != 0))
		if (mounts_field(l, 1, mp, sizeof(mp)) && !strncmp(mp, "/mnt/", 5) && umount2(mp, 0) &&
		    mount(NULL, mp, NULL, MS_REMOUNT | MS_RDONLY, NULL))
			umount2(mp, MNT_DETACH);
}

static void shutdown_now(int cmd)
{
	log_line("init", "shutting down", 13);
	if (test) {					/* a test instance must not kill the session it runs in */
		run_cmds(1);
		_exit(0);
	}
	if (wdt >= 0) {
		write(wdt, "k", 1);
		if (cmd != RB_AUTOBOOT) {		/* halt / power off: magic close stops the watchdog, no reset later */
			write(wdt, "V", 1);
			close(wdt);
			wdt = -1;
		}
	}
	run_cmds(1);					/* stopNN= in number order */
	/* then everything else, then the daemons in the reverse order of the configuration file (diskd is listed
	   first, so it stops last and unmounts the disks the others wrote to: pvrd writes its recording out on
	   SIGTERM), each given STOP_MS; what is left is killed, written out and unmounted */
	stop_others();
	for (int i = ndm - 1; i >= 0; i--)
		if (dm[i].pid > 0 && kill(dm[i].pid, SIGTERM) == 0) {
			pid_t p = dm[i].pid;

			wait_gone(&p, 1, STOP_MS);
		}
	kill(-1, SIGKILL);				/* every process but us */
	wdt_feed();
	sync();
	umount_mnt();
	sync();
	reboot(cmd);
}

static void on_chld(int sig)
{
	(void)sig;
}

static void reap(void)
{
	pid_t p;

	while ((p = waitpid(-1, NULL, WNOHANG)) > 0) {
		if (p == pid_login)
			pid_login = 0;
		for (int i = 0; i < ndm; i++)
			if (p == dm[i].pid)
				dm[i].pid = 0;
		for (int i = 0; i < MAX_TELNET; i++)
			if (p == pid_tel[i])
				pid_tel[i] = 0;
	}
}

int main(int argc, char **argv)
{
	int port, use_uart, ufd, lfd, ntel, sfd, kfd;
	long next_feed = 0, began = 0;
	char *login[] = { "/bin/login", NULL };
	char *telnetd[] = { "telnetd", "-i", NULL };
	const char *telnetd_path = "/bin/busybox";

	(void)argc; (void)argv;
	test = getpid() != 1 || getenv("INITD_TEST");
	if (!test)
		sys_start();
	if (test && getenv("ARIVA_LOGIN"))
		login[0] = getenv("ARIVA_LOGIN");
	if (test && getenv("ARIVA_TELNETD"))
		telnetd_path = getenv("ARIVA_TELNETD");
	signal(SIGPIPE, SIG_IGN);
	{						/* a dying child interrupts poll(): it is reaped at once */
		struct sigaction sa = { .sa_handler = on_chld };

		sigaction(SIGCHLD, &sa, NULL);
		sa.sa_handler = on_hup;
		sigaction(SIGHUP, &sa, NULL);
		sa.sa_handler = on_term;			/* busybox reboot: SIGTERM, halt: SIGUSR1, poweroff: SIGUSR2 */
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGUSR1, &sa, NULL);
		sigaction(SIGUSR2, &sa, NULL);
	}

	mkdir(LOG_DIR, 0755);
	sfd = log_socket();
	kfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (kfd >= 0)
		lseek(kfd, 0, SEEK_END);		/* only messages from now on */
	conf_load(getenv("INITD_CONF") ? getenv("INITD_CONF") : test ? "/nonexistent" : CONF_FILE);
	if (test && !getenv("INITD_CONF"))
		ndm = 0;					/* test mode starts no daemons unless a file is given */
	if (!test) {
		if (!uart_on)
			blind();
		if (memlog)
			log_line("mem", mem_first, strlen(mem_first));	/* (before the root switch) */
		mem_stage("root and configuration");
		modules_start();			/* the kernel modules, then sysctl.conf and startNN=, before the daemons */
		mem_stage("modules");
		sysctl_load(SYSCTL_FILE, "/proc/sys");
	} else if (getenv("INITD_SYSCTL")) {
		sysctl_load(getenv("INITD_SYSCTL"), getenv("INITD_SYSCTL_DIR") ? getenv("INITD_SYSCTL_DIR") : "/proc/sys");
	}
	if (!test || getenv("INITD_CONF"))
		run_cmds(0);
	mem_stage("start commands");
	port = telnet_port;
	if (test && getenv("INITD_TELNET_PORT"))
		port = atoi(getenv("INITD_TELNET_PORT"));
	log_line("init", "started", 7);
	if (!test && wdt < 0)
		log_line("init", "no /dev/watchdog: the box will not reset if init hangs", 52);
	use_uart = test ? getenv("ARIVA_UART") != NULL : uart_on;
	if (!port)
		log_line("init", "telnetd=0: no telnet", 20);
	ufd = use_uart ? uart_open() : -1;
	if (ufd >= 0)
		write(ufd, PROMPT, sizeof(PROMPT) - 1);
	lfd = -1;
	for (;;) {
		struct pollfd pf[4 + MAX_DAEMONS];
		int n = 0, iu = -1, il = -1, is = -1, ik = -1, ip[MAX_DAEMONS], to = WDT_FEED_MS;
		long t = now_ms();

		if (want_cmd)
			shutdown_now(want_cmd);
		reap();
		if (want_reload) {				/* open sessions stay; only new ones are affected */
			want_reload = 0;
			reload_telnet(getenv("INITD_CONF") ? getenv("INITD_CONF") : CONF_FILE);
			port = telnet_port;
			if (test && port && getenv("INITD_TELNET_PORT"))
				port = atoi(getenv("INITD_TELNET_PORT"));
			if (!port && lfd >= 0) {
				close(lfd);
				lfd = -1;
			}
		}
		daemons_run(t);					/* (re)start whatever is not running */
		if (!began)
			began = t;
		mem_later(t - began);
		if (lfd < 0 && port)
			lfd = listen_tcp(port);			/* retried until the network stack is up */
		for (ntel = 0; ntel < MAX_TELNET && pid_tel[ntel]; ntel++)
			;
		if (ufd >= 0 && !pid_login) {
			pf[n] = (struct pollfd){ .fd = ufd, .events = POLLIN };
			iu = n++;
		}
		if (lfd >= 0 && ntel < MAX_TELNET) {
			pf[n] = (struct pollfd){ .fd = lfd, .events = POLLIN };
			il = n++;
		}
		if (sfd >= 0) { pf[n] = (struct pollfd){ .fd = sfd, .events = POLLIN }; is = n++; }
		if (kfd >= 0) { pf[n] = (struct pollfd){ .fd = kfd, .events = POLLIN }; ik = n++; }
		for (int i = 0; i < ndm; i++) {
			ip[i] = -1;
			if (dm[i].pipe[0] >= 0) { pf[n] = (struct pollfd){ .fd = dm[i].pipe[0], .events = POLLIN }; ip[i] = n++; }
		}
		if (wdt >= 0 && t >= next_feed) {
			write(wdt, "k", 1);
			next_feed = t + WDT_FEED_MS;
		}
		for (int i = 0; i < ndm; i++)			/* wake up when a dead daemon may be restarted */
			if (!dm[i].pid && dm[i].retry - t < to)
				to = dm[i].retry - t > 0 ? (int)(dm[i].retry - t) : 1;
		poll(pf, (nfds_t)n, to);			/* SIGCHLD (EINTR) or timeout: just go round again */
		if (is >= 0 && (pf[is].revents & POLLIN))
			log_syslog(sfd);
		if (ik >= 0 && (pf[ik].revents & POLLIN))
			log_kmsg(kfd);
		for (int i = 0; i < ndm; i++)
			if (ip[i] >= 0 && (pf[ip[i]].revents & POLLIN))
				log_pipe(&dm[i]);
		if (iu >= 0 && (pf[iu].revents & POLLIN)) {
			char c;

			if (read(ufd, &c, 1) == 1) {
				/* hand the port to login: it reopens it itself as stdio */
				close(ufd);
				ufd = -1;
				{
					int io = open(UART, O_RDWR | O_CLOEXEC);	/* spawn() dup2()s it to 0..2 */

					if (io >= 0) {
						if (tio_have)		/* canonical mode and echo back for login and the shell */
							tcsetattr(io, TCSANOW, &tio_sane);
						pid_login = spawn(login[0], login, io, 1, -1);
						if (pid_login < 0)
							pid_login = 0;
						close(io);
					}
				}
			}
		}
		if (use_uart && ufd < 0 && !pid_login) {
			ufd = uart_open();
			if (ufd >= 0)
				write(ufd, PROMPT, sizeof(PROMPT) - 1);
		}
		if (il >= 0 && (pf[il].revents & POLLIN)) {
			int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);	/* spawn() dup2()s it to 0..2 */

			if (c >= 0) {
				pid_tel[ntel] = spawn(telnetd_path, telnetd, c, 0, -1);
				if (pid_tel[ntel] < 0)
					pid_tel[ntel] = 0;
				close(c);
			}
		}
	}
}
