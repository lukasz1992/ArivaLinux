/* initd: one small PID 1 instead of busybox init + watchdog + telnetd + a permanent login.
 *
 *  - mounts the pseudo file systems, runs /etc/init.d/S05modules, starts the daemons listed in /etc/initd.conf
 *    (default: networkd) and restarts any of them that dies (not more often than every RESTART_MS)
 *  - SIGTERM / SIGUSR1 / SIGUSR2 (busybox reboot / halt / poweroff): stop the other programs, then the daemons in reverse order
 *    (SIGTERM, 10 s each: diskd, listed first, unmounts the disks last), kill what is left, sync, unmount what is under /mnt, reboot(2)
 *  - feeds /dev/watchdog from its main loop (reset when init stops feeding: WDT_TIMEOUT seconds)
 *  - logging: /dev/log (syslog datagrams), /dev/kmsg (kernel messages, new ones only; boot messages stay in dmesg) and
 *    the stdout/stderr of the daemons go to /var/log/messages; at LOG_MAX bytes it is renamed to messages.1 (the old
 *    messages.1 is removed), so at most 2 * LOG_MAX bytes of RAM
 *  - UART console: prints a prompt, waits for a byte, then runs /bin/login on it; back to waiting after logout
 *  - telnet: listens on port 23 (or as set in /etc/initd.conf, can be off), runs "telnetd -i" with the connection as stdio only while a client is connected
 *
 * /etc/initd.conf: one daemon per line, "PATH [ARG...]" split on blanks (no quoting); empty lines and lines starting
 * with # are ignored; at most MAX_DAEMONS lines.  The line "telnet off" (or "telnet PORT") sets the telnet listener
 * (default: port 23).  Each daemon's output is logged under its file name.
 * Only init and the listed daemons stay resident; busybox is in RAM only while a session is open (no-MMU: every process
 * has its own copy of the binary).  Everything runs in one poll() loop, children are started with vfork.
 * INITD_TEST=1 (or a PID other than 1): no mounts, no modules, no watchdog, ports from INITD_TELNET_PORT.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <net/if.h>
#include <linux/watchdog.h>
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
#define MAX_ARGS	8
#define RESTART_MS	1000
#define BACKOFF_MAX_MS	60000		/* a daemon that keeps dying: restarted at most this rarely */
#define STABLE_MS	30000		/* a daemon that ran this long starts again from RESTART_MS */
#define STOP_MS		10000		/* shutting down: how long a program is given to end after SIGTERM */
#ifndef CONF_FILE
#define CONF_FILE	"/etc/initd.conf"
#endif
#define UART		"/dev/ttyS0"
#define PROMPT		"\nPress any key to activate the console\n"	/* OPOST/ONLCR adds the \r */
#define MODULES_WAIT_MS	30000		/* S05modules: the watchdog is fed while waiting, at most this long */

static int test;
static struct termios tio_sane;			/* the UART settings before initd changed them: login gets these */
static int tio_have;
static pid_t pid_login, pid_tel[MAX_TELNET];
static int wdt = -1;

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
static int telnet_port = 23;			/* 0: no telnet listener ("telnet off" in the configuration file) */

static void conf_load(const char *path)
{
	FILE *f = fopen(path, "r");
	char l[256];

	if (f) {
		while (ndm < MAX_DAEMONS && fgets(l, sizeof(l), f)) {
			struct daemon *d = &dm[ndm];
			char *p, *save;
			int k = 0;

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
			if (!strncmp(p, "telnet", 6) && (p[6] == ' ' || p[6] == '\t' || !p[6])) {	/* option, not a daemon */
				p += 6 + strspn(p + 6, " \t");
				telnet_port = !strcmp(p, "off") ? 0 : atoi(p) > 0 ? atoi(p) : 23;
				continue;
			}
			strcpy(d->line, p);
			for (p = strtok_r(d->line, " \t", &save); p && k < MAX_ARGS; p = strtok_r(NULL, " \t", &save))
				d->argv[k++] = p;
			d->argv[k] = NULL;
			if (p)
				LOG_STR("init", "initd.conf: too many arguments, the rest ignored");
			d->tag = strrchr(d->argv[0], '/') ? strrchr(d->argv[0], '/') + 1 : d->argv[0];
			ndm++;
		}
		fclose(f);
	} else {
		strcpy(dm[0].line, "/sbin/networkd");		/* no file: the one daemon every image has */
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

			log_line("init", m, (size_t)snprintf(m, sizeof(m), "restarting %s (waited %ld ms)", d->tag,
							     d->backoff));
		}
		d->pid = spawn(d->argv[0], d->argv, -1, 0, d->pipe[1]);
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

static void sys_start(void)
{
	char *mods[] = { "/bin/sh", "/etc/init.d/S05modules", "start", NULL };
	pid_t p;

	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mkdir("/dev/pts", 0755); mkdir("/run", 0755); mkdir("/tmp", 01777); mkdir("/var/log", 0755);
	chmod("/tmp", 01777);				/* mkdir is subject to the umask */
	mount("devpts", "/dev/pts", "devpts", 0, NULL);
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
	wdt = open("/dev/watchdog", O_WRONLY | O_CLOEXEC);	/* the daemons must not inherit it */
	if (wdt >= 0) {
		int t = WDT_TIMEOUT;

		ioctl(wdt, WDIOC_SETTIMEOUT, &t);
		write(wdt, "k", 1);
	}
	p = spawn(mods[0], mods, -1, 0, -1);
	for (long end = now_ms() + MODULES_WAIT_MS; waitpid(p, NULL, WNOHANG) == 0 && now_ms() < end; ) {
		if (wdt >= 0)				/* module loading must not run into the watchdog timeout */
			write(wdt, "k", 1);
		usleep(100000);
	}						/* still running after MODULES_WAIT_MS: reaped later by the main loop */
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
	if (test)
		_exit(0);				/* a test instance must not kill the session it runs in */
	if (wdt >= 0) {
		write(wdt, "k", 1);
		if (cmd != RB_AUTOBOOT) {		/* halt / power off: magic close stops the watchdog, no reset later */
			write(wdt, "V", 1);
			close(wdt);
			wdt = -1;
		}
	}
	/* first everything else, then the daemons in the reverse order of the configuration file (diskd is listed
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
	long next_feed = 0;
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
	port = telnet_port;
	if (test && getenv("INITD_TELNET_PORT"))
		port = atoi(getenv("INITD_TELNET_PORT"));
	log_line("init", "started", 7);
	if (!test && wdt < 0)
		log_line("init", "no /dev/watchdog: the box will not reset if init hangs", 52);
	use_uart = !test || getenv("ARIVA_UART");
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
		daemons_run(t);					/* (re)start whatever is not running */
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
				close(c);
			}
		}
	}
}
