/* ctl.h: pvrd's control socket (ctl.c): the client slots, the line reader and the reply functions. */
#ifndef PVRD_CTL_H
#define PVRD_CTL_H

#include <poll.h>
#include "proto.h"

struct ctl_client {
	int fd;				/* -1: free slot */
	unsigned uid;			/* unique per connection: a waiting request finds its client by it */
	unsigned len;			/* bytes in buf */
	int skip;			/* the tail of a too long line: dropped up to its '\n' */
	int wait;			/* a request of this connection is pending: its later lines wait */
	int events;			/* this connection gets the "event" lines */
	int trunc;			/* a data line was cut */
	char buf[PVRD_LINE_MAX];
};

extern struct ctl_client ctl_cl[PVRD_CLIENTS];

int ctl_listen(const char *path);
void ctl_accept(int ls);
void ctl_drop(struct ctl_client *k);
void ctl_input(const struct pollfd *p, int n);
void ctl_resume(struct ctl_client *k);
struct ctl_client *ctl_find(unsigned uid);
int ctl_pollfds(struct pollfd *p);	/* fills p for the client slots, returns how many */

void ctl_line(struct ctl_client *k, const char *fmt, ...);	/* "+ ..." data line */
void ctl_end(struct ctl_client *k, const char *fmt, ...);	/* the final "ok ..." / "err ..." line */
void ctl_event(const char *text);				/* "event TEXT" to every connection with events on */

void ctl_command(struct ctl_client *k, char *line);		/* pvrd.c: one request line, NUL terminated */

#endif
