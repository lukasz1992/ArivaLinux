/* ctl.h - the control socket of pvrd and networkd (ctl.c): clients, line framing, non-blocking replies.
 * The daemon's proto.h says CTL_MAX (clients at a time), CTL_LINE_MAX (a line with its newline) and CTL_VFMT (its
 * vsnprintf; returns the full length) */
#ifndef COMMON_CTL_H
#define COMMON_CTL_H
#include <poll.h>
#include "proto.h"

struct ctl_client {
	int fd;				/* -1: free slot */
	unsigned uid;			/* unique per connection: a waiting request finds its client by it */
	int events;			/* this connection gets the "event" lines */
	int wait;			/* a reply is pending: no more requests are read until it is sent */
	int skip;			/* dropping the rest of a too long line */
	int trunc;			/* a data line of this reply did not fit: the final line becomes an error */
	unsigned int len;
	char buf[CTL_LINE_MAX];
};

extern struct ctl_client ctl_cl[CTL_MAX];

int ctl_open(const char *path);		/* listening socket (0600), or -1; the first call also frees the slots */
void ctl_accept(int ls);
int ctl_pollfds(struct pollfd *p);	/* the clients' poll entries; returns how many */
void ctl_input(const struct pollfd *p, int n);
void ctl_resume(struct ctl_client *k);	/* after a pending reply: the requests already buffered */
struct ctl_client *ctl_find(unsigned uid);
void ctl_drop(struct ctl_client *k);

/* one line to client k (the newline is added); dropped on a full socket. ctl_line: a "+ " data line;
 * ctl_end: the final "ok/err" line ("err reply truncated" when a data line did not fit). */
void ctl_line(struct ctl_client *k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void ctl_end(struct ctl_client *k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void ctl_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));	/* "event ..." to "events on" clients */

/* provided by the daemon: one request line (no newline, not empty) */
void ctl_command(struct ctl_client *k, char *line);
#endif
