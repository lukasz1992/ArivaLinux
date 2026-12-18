/* ctl.h - the control socket of networkd (proto.h): clients, line framing, non-blocking replies */
#ifndef CTL_H
#define CTL_H
#include <poll.h>
#include "proto.h"

#define CTL_MAX	4			/* clients at a time */

struct ctl_client {
	int fd;				/* -1: free slot */
	int events;			/* "events on" */
	int wait;			/* a reply is pending (scan): no more requests are read until it is sent */
	int skip;			/* dropping the rest of a too long line */
	int trunc;			/* a data line of this reply did not fit: the final line becomes an error */
	unsigned int len;
	char buf[NETD_LINE_MAX];
};

extern struct ctl_client ctl_cl[CTL_MAX];

int ctl_open(const char *path);		/* listening socket (0600), or -1; the first call also frees the slots */
void ctl_accept(int ls);
int ctl_pollfds(struct pollfd *p);	/* the clients' poll entries; returns how many */
void ctl_input(const struct pollfd *p, int n);
void ctl_resume(struct ctl_client *k);	/* after a pending reply: the requests already buffered */
void ctl_drop(struct ctl_client *k);

/* one line to client k (the newline is added); dropped on a full socket. ctl_line: a "+ " data line;
 * ctl_end: the final "ok/err" line ("err reply truncated" when a data line did not fit). */
void ctl_line(struct ctl_client *k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void ctl_end(struct ctl_client *k, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void ctl_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));	/* "event ..." to "events on" clients */
/* "..." of an SSID (or any bytes) for a reply: d needs 4 * strlen(s) + 3 */
void ctl_quote(char *d, const char *s);

/* provided by networkd.c: one request line (no newline, not empty) */
void ctl_command(struct ctl_client *k, char *line);
#endif
