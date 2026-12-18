/* modalias: load the kernel modules that match device aliases, without a shell or busybox modprobe.
 *
 *   modalias                  kernel uevent helper (/proc/sys/kernel/hotplug): the alias comes in $MODALIAS
 *   modalias ALIAS...         the same for each ALIAS (S05modules: the devices that were there before the helper)
 *   modalias -f               only free the .ko files of the loaded modules (see below)
 *
 * An alias is matched (glob: * ? [...]) against the "alias PATTERN MODULE" lines of /lib/modules/<release>/modules.alias;
 * the module and its dependencies (modules.dep, dependencies first) go in with finit_module().  Modules that are already
 * loaded are skipped.  FREE_LOADED=1 in /etc/modules.conf: afterwards the .ko files of every loaded module are deleted
 * (the initramfs lives in RAM; the module cannot be loaded again, rmmod still works).
 * Messages go to /dev/kmsg (the helper has no stdout).  No stdio, printf or malloc: the whole program stays a few KB.
 */
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

#define MAX_DEPTH	16
#define FILE_MAX	(16 << 10)

static char dir[96];
static char dep[FILE_MAX], mods[8192];		/* modules.dep, /proc/modules (alias file: read in pieces) */

static void say(const char *a, const char *b, const char *c)
{
	int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	char m[256] = "modalias: ";

	if (fd < 0)
		return;
	strncat(m, a, 80); strncat(m, b, 80); strncat(m, c ? c : "", 80); strcat(m, "\n");
	write(fd, m, strlen(m));
	close(fd);
}

static char *cat3(char *out, size_t sz, const char *a, const char *b, const char *c)
{
	out[0] = 0;
	strncat(out, a, sz - 1);
	strncat(out, b, sz - 1 - strlen(out));
	strncat(out, c, sz - 1 - strlen(out));
	return out;
}

/* whole file into buf (NUL terminated); -1 if it does not exist */
static long readfile(const char *path, char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	long n = 0, r;

	if (fd < 0)
		return -1;
	while (n < (long)sz - 1 && (r = read(fd, buf + n, sz - 1 - (size_t)n)) > 0)
		n += r;
	close(fd);
	buf[n] = 0;
	return n;
}

/* glob match: * ? [abc] [a-z] [!x] (what modules.alias uses) */
static int glob(const char *p, const char *s)
{
	for (; *p; p++, s++) {
		if (*p == '*') {
			while (p[1] == '*')
				p++;
			if (!p[1])
				return 1;
			for (; *s; s++)
				if (glob(p + 1, s))
					return 1;
			return 0;
		}
		if (!*s)
			return 0;
		if (*p == '[') {
			const char *q = p + 1;
			int neg = *q == '!' || *q == '^', ok = 0;

			q += neg;
			do {
				if (q[1] == '-' && q[2] && q[2] != ']') {
					ok |= *s >= q[0] && *s <= q[2];
					q += 3;
				} else
					ok |= *s == *q++;
			} while (*q && *q != ']');
			if (!*q || ok == neg)
				return 0;
			p = q;
		} else if (*p != '?' && *p != *s)
			return 0;
	}
	return !*s;
}

/* module name as the kernel shows it: file name without directory and .ko, '-' -> '_' */
static void modname(const char *path, size_t len, char *out, size_t sz)
{
	const char *b = path, *e = path + len;
	size_t i;

	for (const char *t = path; t < e; t++)
		if (*t == '/')
			b = t + 1;
	if (e - b > 3 && !memcmp(e - 3, ".ko", 3))
		e -= 3;
	for (i = 0; b < e && i + 1 < sz; b++)
		out[i++] = *b == '-' ? '_' : *b;
	out[i] = 0;
}

static int loaded(const char *name)
{
	size_t n = strlen(name);

	if (readfile("/proc/modules", mods, sizeof(mods)) < 0)
		return 0;
	for (char *l = mods; *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l))
		if (!strncmp(l, name, n) && l[n] == ' ')
			return 1;
	return 0;
}

/* the modules.dep line of a module (by name): start of the path, *colon set to the ':' */
static const char *dep_line(const char *name, const char **colon)
{
	char nm[64];

	for (const char *l = dep; *l; ) {
		const char *c = strchr(l, ':'), *nl = strchr(l, '\n');

		if (!nl)
			nl = l + strlen(l);
		if (c && c < nl) {
			modname(l, (size_t)(c - l), nm, sizeof(nm));
			if (!strcmp(nm, name)) {
				*colon = c;
				return l;
			}
		}
		l = *nl ? nl + 1 : nl;
	}
	return NULL;
}

static int load(const char *name, int depth)
{
	const char *l, *c, *p, *nl;
	char path[256], fn[384];
	const char *dv[32];
	size_t dl[32];
	int n = 0, fd, r;

	if (loaded(name))
		return 0;
	if (depth > MAX_DEPTH || !(l = dep_line(name, &c)))
		return -1;
	nl = strchr(c, '\n');
	if (!nl)
		nl = c + strlen(c);
	memcpy(path, l, (size_t)(c - l) < sizeof(path) - 1 ? (size_t)(c - l) : sizeof(path) - 1);
	path[(size_t)(c - l) < sizeof(path) - 1 ? (size_t)(c - l) : sizeof(path) - 1] = 0;
	for (p = c + 1; p < nl && n < 32; ) {		/* dependencies: space separated paths */
		while (p < nl && *p == ' ')
			p++;
		if (p >= nl)
			break;
		dv[n] = p;
		while (p < nl && *p != ' ')
			p++;
		dl[n] = (size_t)(p - dv[n]);
		n++;
	}
	while (n--) {					/* modules.dep: the deepest dependency is the last one */
		char dn[64];

		modname(dv[n], dl[n], dn, sizeof(dn));
		if (load(dn, depth + 1))
			return -1;
	}
	if ((fd = open(cat3(fn, sizeof(fn), dir, "/", path), O_RDONLY | O_CLOEXEC)) < 0) {
		say("cannot open ", fn, NULL);
		return -1;
	}
	r = (int)syscall(SYS_finit_module, fd, "", 0);
	close(fd);
	if (r && !loaded(name)) {
		say("cannot load ", name, NULL);
		return -1;
	}
	return 0;
}

/* go over modules.alias in pieces (it can be bigger than a buffer) */
static void alias(const char *a)
{
	static char buf[8192];
	char fn[160], done[8][64];
	int fd, nd = 0;
	size_t have = 0;
	ssize_t r;

	if ((fd = open(cat3(fn, sizeof(fn), dir, "/modules.alias", ""), O_RDONLY | O_CLOEXEC)) < 0)
		return;
	while ((r = read(fd, buf + have, sizeof(buf) - 1 - have)) > 0 || have) {
		char *l = buf, *nl;

		have += r > 0 ? (size_t)r : 0;
		buf[have] = 0;
		while ((nl = strchr(l, '\n')) || (r <= 0 && *l)) {
			char *pat, *m, *e, mod[64];
			int i;

			if (nl)
				*nl = 0;
			if (!strncmp(l, "alias ", 6)) {
				pat = l + 6;
				m = strchr(pat, ' ');
				if (m) {
					*m++ = 0;
					e = m + strcspn(m, " \t\r");
					modname(m, (size_t)(e - m), mod, sizeof(mod));
					for (i = 0; i < nd && strcmp(done[i], mod); i++)
						;
					if (i == nd && glob(pat, a)) {
						if (nd < 8)
							strcpy(done[nd++], mod);
						if (!loaded(mod) && !load(mod, 0))
							say(mod, " loaded for ", a);
					}
				}
			}
			if (!nl) {
				l += strlen(l);
				break;
			}
			l = nl + 1;
		}
		have -= (size_t)(l - buf);
		memmove(buf, l, have);
		if (r <= 0)
			break;
	}
	close(fd);
}

static int free_wanted(void)
{
	static char c[1024];
	char *p;

	if (readfile("/etc/modules.conf", c, sizeof(c)) < 0)
		return 0;
	for (p = c; (p = strstr(p, "FREE_LOADED=")); p += 12)
		if (p == c || p[-1] == '\n')
			return p[12] == '1';
	return 0;
}

/* FREE_LOADED: delete the .ko file of every loaded module */
static void free_loaded(void)
{
	char nm[64], path[256], fn[384];

	if (!free_wanted())
		return;
	for (const char *l = dep; *l; ) {
		const char *c = strchr(l, ':'), *nl = strchr(l, '\n');

		if (!nl)
			nl = l + strlen(l);
		if (c && c < nl && (size_t)(c - l) < sizeof(path)) {
			memcpy(path, l, (size_t)(c - l));
			path[c - l] = 0;
			modname(path, strlen(path), nm, sizeof(nm));
			if (loaded(nm))
				unlink(cat3(fn, sizeof(fn), dir, "/", path));
		}
		l = *nl ? nl + 1 : nl;
	}
}

int main(int argc, char **argv)
{
	struct utsname u;
	const char *env = getenv("MODALIAS"), *act = getenv("ACTION");
	char fn[160];

	if (uname(&u))
		return 1;
	cat3(dir, sizeof(dir), "/lib/modules/", u.release, "");
	if (readfile(cat3(fn, sizeof(fn), dir, "/modules.dep", ""), dep, sizeof(dep)) < 0)
		dep[0] = 0;
	if (argc > 1 && !strcmp(argv[1], "-f")) {
		free_loaded();
		return 0;
	}
	if (act) {				/* uevent helper: argv[1] is the subsystem; only "add" events carry work */
		if (strcmp(act, "add") || !env)
			return 0;
		alias(env);
	} else
		for (int i = 1; i < argc; i++)
			alias(argv[i]);
	free_loaded();
	return 0;
}
