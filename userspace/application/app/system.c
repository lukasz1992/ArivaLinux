#include <signal.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "db.h"
#include "system.h"
#include "../svc/disk.h"
#include "../dvb/epg.h"

#define BACKUP	"ariva-backup"
#define IMAGE	"ALiLinux.abs"
#define N(a)	((int)(sizeof(a) / sizeof((a)[0])))

/* what makes up the configuration (the guide kept in flash, epg, is not worth taking along) */
static const char *const files[] = { "settings", "channels", "timers", "transponders", "stations.txt", "recdisk",
				     "iptv-address" };

const char *system_disk(char *mount, size_t n)
{
#ifdef GFX_HOST
	const char *d = getenv("APP_DISK");

	if (!d)
		return "disk.none";
	snprintf(mount, n, "%s", d);
	return NULL;
#else
	struct disk_info d[8];
	int i, count = disk_list(d, N(d));

	for (i = 0; i < count; i++)
		if (d[i].mount[0]) {
			snprintf(mount, n, "%s", d[i].mount);
			return NULL;
		}
	return "disk.none";
#endif
}

/* whole or not at all: beside, then over the old one.  0: there is none to copy */
static int copy(const char *from, const char *to)
{
	char tmp[272], buf[1024];
	int in = open(from, O_RDONLY | O_CLOEXEC), out, n, ok = 1;

	if (in < 0)
		return errno == ENOENT ? 0 : -1;
	snprintf(tmp, sizeof(tmp), "%s.new", to);
	out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (out < 0) {
		close(in);
		return -1;
	}
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n) {
			ok = 0;
			break;
		}
	if (n < 0 || fsync(out))
		ok = 0;
	close(in);
	if (close(out))
		ok = 0;
	if (ok && !rename(tmp, to))
		return 1;
	unlink(tmp);
	return -1;
}

static int transfer(const char *mount, int restore)
{
	char conf[256], disk[256];
	int i, r, n = 0, none = 0;

	if (!restore) {
		snprintf(disk, sizeof(disk), "%s/" BACKUP, mount);
		mkdir(disk, 0700);
	}
	for (i = 0; i < N(files); i++) {
		db_conf_path(files[i], conf, sizeof(conf));
		snprintf(disk, sizeof(disk), "%s/" BACKUP "/%s", mount, files[i]);
		r = restore ? copy(disk, conf) : copy(conf, disk);
		if (r < 0)
			return -1;
		n += r;
		none |= !r << i;
	}
	/* what was not there goes on the other side too: timers of before are not those of the copy */
	for (i = 0; n && i < N(files); i++)
		if (none >> i & 1) {
			db_conf_path(files[i], conf, sizeof(conf));
			snprintf(disk, sizeof(disk), "%s/" BACKUP "/%s", mount, files[i]);
			unlink(restore ? conf : disk);
		}
	sync();
	return n;
}

int system_backup(const char *mount)
{
	disk_writable(mount);
	db_save_settings();
	return transfer(mount, 0);
}

int system_restore(const char *mount)
{
	char dir[256];

	db_conf_path("", dir, sizeof(dir));
	mkdir(dir, 0755);
	return transfer(mount, 1);
}

#define INITD	"/etc/initd.conf"

int system_telnet(void)
{
	char line[256];
	int on = 1;
	FILE *f = fopen(INITD, "re");

	if (!f)
		return 1;
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, "telnetd=", 8))
			on = line[8] != '0';
	fclose(f);
	return on;
}

/* the telnetd= line of initd's file (added when there is none); initd reads it again on SIGHUP */
int system_set_telnet(int on)
{
	char line[512];
	FILE *f = fopen(INITD, "re"), *t;
	int done = 0, ended = 1;	/* the last line kept had its newline */

	if (!f)
		return 0;
	if (!(t = fopen(INITD ".new", "we"))) {
		fclose(f);
		return 0;
	}
	while (fgets(line, sizeof(line), f))
		if (strncmp(line, "telnetd=", 8)) {
			fputs(line, t);
			ended = strchr(line, '\n') != NULL;
		} else if (!done) {
			fprintf(t, "telnetd=%d\n", on);
			done = 1;
		}
	if (!done && !ended)
		fputc('\n', t);
	if (!done)
		fprintf(t, "telnetd=%d\n", on);
	fclose(f);
	if (fclose(t) || rename(INITD ".new", INITD))
		return 0;
#ifndef GFX_HOST
	kill(1, SIGHUP);
#endif
	return 1;
}

void system_forget(int network)
{
	char path[256];
	int i;

	for (i = 0; i < N(files); i++) {
		db_conf_path(files[i], path, sizeof(path));
		unlink(path);
	}
	db_conf_path("guide", path, sizeof(path));
	epg_forget(path);
	if (network)
		unlink("/etc/networkd.conf");
	system_set_telnet(1);
}

/* aliupdate with these options on the image; said: its last line.  0: it succeeded */
static int aliupdate(const char *option, const char *image, char *said, size_t size)
{
	char *argv[] = { "aliupdate", (char *)option, (char *)"-p", (char *)image, NULL };
	int p[2], pid, status = -1, n;
	char buf[128];
	size_t len = 0;

	said[0] = 0;
	if (pipe(p))
		return -1;
	pid = vfork();
	if (!pid) {
		dup2(p[1], 1);
		dup2(p[1], 2);
		close(p[0]);
		close(p[1]);
		execv("/bin/aliupdate", argv);
		_exit(127);
	}
	close(p[1]);
	while (pid > 0 && (n = read(p[0], buf, sizeof(buf))) > 0) {
		int i;

		for (i = 0; i < n; i++) {
			if (len && said[len - 1] == '\n')
				len = 0;	/* a new line begins */
			if (len + 1 < size)
				said[len++] = buf[i];
			said[len] = 0;
		}
	}
	close(p[0]);
	if (pid > 0)
		waitpid(pid, &status, 0);
	said[strcspn(said, "\n")] = 0;
	if (status && !said[0])
		snprintf(said, size, "aliupdate: %s", pid < 0 ? "vfork" : "?");
	return status;
}

static char said[160];

static struct system_image images[SYSTEM_IMAGES];
static int nimages;

static int by_name(const void *a, const void *b)
{
	const char *x = ((const struct system_image *)a)->name, *y = ((const struct system_image *)b)->name;

	/* ALiLinux.abs, the usual one, first */
	if (!strcmp(x, IMAGE) != !strcmp(y, IMAGE))
		return !strcmp(x, IMAGE) ? -1 : 1;
	return strcasecmp(x, y);
}

int system_images(const char *mount)
{
	DIR *d = opendir(mount);
	struct dirent *e;

	nimages = 0;
	while (d && nimages < SYSTEM_IMAGES && (e = readdir(d))) {
		struct system_image *m = &images[nimages];
		size_t len = strlen(e->d_name);
		char path[384];
		struct stat st;

		if (len < 5 || len >= sizeof(m->name) || e->d_name[0] == '.' || strcasecmp(e->d_name + len - 4, ".abs"))
			continue;
		snprintf(path, sizeof(path), "%s/%s", mount, e->d_name);
		if (stat(path, &st) || !S_ISREG(st.st_mode))
			continue;
		memcpy(m->name, e->d_name, len + 1);
		m->kib = (unsigned int)(st.st_size / 1024);
		nimages++;
	}
	if (d)
		closedir(d);
	qsort(images, nimages, sizeof(images[0]), by_name);
	return nimages;
}

const struct system_image *system_image(int i)
{
	return i >= 0 && i < nimages ? &images[i] : NULL;
}

const char *system_update_check(const char *mount, int i)
{
	char path[256];

	if (!system_image(i))
		return "upd.none";
	snprintf(path, sizeof(path), "%s/%s", mount, images[i].name);
	return aliupdate("-c", path, said, sizeof(said)) ? said : NULL;
}

const char *system_update_run(const char *mount, int i)
{
	char path[256];
	int auto_file;

	if (!system_image(i))
		return "upd.none";
	snprintf(path, sizeof(path), "%s/%s", mount, images[i].name);
	/* -d only for the name diskd writes by itself: left there, it would update the box again.  Another stays. */
	auto_file = !strcmp(images[i].name, IMAGE);
	if (auto_file)
		disk_writable(mount);
	return aliupdate(auto_file ? "-d" : "-p", path, said, sizeof(said)) ? said : NULL;
}
