/* net.c: see net.h */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "net.h"
#include "../../fetch/fetchlib.h"

/* a request is a thread of this program (fetch/fetchlib.h): data goes to out, which is the callee's from here on */
static int start(struct fetch *f, const char *url, const char *post, int streaming, int start_s, int out, int out2)
{
	int err[2];

	signal(SIGPIPE, SIG_IGN);
	if (pipe2(err, O_CLOEXEC)) {
		close(out);
		if (out2 >= 0)
			close(out2);
		return -1;
	}
	f->job = fetch_job_start(url, post, streaming, f->max_height ? f->max_height : 720, start_s, out, out2, err[1]);
	if (!f->job) {
		close(err[0]);
		return -1;
	}
	fcntl(err[0], F_SETFL, O_NONBLOCK);
	f->errfd = err[0];
	return 0;
}

/* the same to its owner as a request that has failed: nobody waits for it */
static int not_started(struct fetch *f)
{
	f->done = f->status = 1;
	return -1;
}

int fetch_stream(struct fetch *f, const char *url)
{
	int data[2], sound[2];
	int from = f->start_s;		/* (taken for this request only: fetch_kill clears it) */

	fetch_kill(f);
	if (pipe2(data, O_CLOEXEC))
		return not_started(f);
	if (pipe2(sound, O_CLOEXEC)) {
		close(data[0]);
		close(data[1]);
		return not_started(f);
	}
	if (start(f, url, NULL, 1, from, data[1], sound[1])) {
		close(data[0]);
		close(sound[0]);
		return not_started(f);
	}
	f->datafd = data[0];
	f->datafd2 = sound[0];
	return 0;
}

int fetch_get(struct fetch *f, const char *url, const char *post, const char *file)
{
	struct stat sb;
	int out;

	fetch_kill(f);
	/* a request just dropped must not write into the new one.  Only a plain file is removed: /dev/null is a
	 * destination too, and in its place there must not appear a file that eats the memory */
	if (!lstat(file, &sb) && !S_ISCHR(sb.st_mode))
		unlink(file);
	out = open(file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (out < 0 || start(f, url, post, 0, 0, out, -1))
		return not_started(f);
	return 0;
}

static void line(struct fetch *f, const char *s)
{
	if (!strncmp(s, "type ", 5))
		snprintf(f->type, sizeof(f->type), "%s", s + 5);
	else if (!strncmp(s, "start ", 6)) {
		f->from_ms = atoi(s + 6);
		fprintf(stderr, "application: film starts at %d ms\n", f->from_ms);
	} else if (!strncmp(s, "seek ", 5))
		f->seekable = atoi(s + 5);
	else if (!strncmp(s, "file ", 5)) {	/* the player reads by itself (fetch/remote.h) */
		if (f->datafd >= 0)
			close(f->datafd);
		f->datafd = atoi(s + 5);
	} else if (!strncmp(s, "title ", 6))
		snprintf(f->title, sizeof(f->title), "%s", s + 6);
	else if (!strncmp(s, "buffer ", 7))
		f->buffering = s[7] == '0';
	else if (!strncmp(s, "err ", 4))
		snprintf(f->err, sizeof(f->err), "%.95s", s + 4);
}

int fetch_poll(struct fetch *f)
{
	int changed = 0;
	ssize_t n;

	if (!f->job)
		return 0;
	while ((n = read(f->errfd, f->buf + f->len, sizeof(f->buf) - 1 - f->len)) > 0) {
		char *p = f->buf, *e;

		f->len += n;
		f->buf[f->len] = 0;
		while ((e = strchr(p, '\n'))) {
			*e = 0;
			if (!strncmp(p, "exit ", 5))
				f->status = atoi(p + 5), f->done = 1;
			else
				line(f, p);
			changed = 1;
			p = e + 1;
		}
		f->len -= p - f->buf;
		memmove(f->buf, p, f->len);
		if (f->len == sizeof(f->buf) - 1)
			f->len = 0;
	}
	if (!n && !f->done)		/* ended without a status */
		f->status = 1, f->done = changed = 1;
	if (f->done) {
		fetch_job_drop(f->job);
		f->job = NULL;
	}
	return changed;
}

void fetch_kill(struct fetch *f)
{
	int max_height = f->max_height;		/* a wish for the next request, not a result of this one */

	fetch_poll(f);			/* a descriptor may be on its way */
	if (f->job)
		fetch_job_drop(f->job);
	if (f->errfd >= 0)
		close(f->errfd);
	if (f->datafd >= 0)
		close(f->datafd);
	if (f->datafd2 >= 0)
		close(f->datafd2);
	memset(f, 0, sizeof(*f));
	f->max_height = max_height;
	f->errfd = f->datafd = f->datafd2 = -1;
}
