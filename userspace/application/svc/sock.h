/* sock.h: the line protocol of the daemons (aliplayerd, pvrd, diskd) over their UNIX sockets */
#ifndef APPLICATION_SOCK_H
#define APPLICATION_SOCK_H

struct sock { int fd, len; char buf[1024]; int skip; };
#define SOCK_INIT { .fd = -1 }

int sock_connect(struct sock *s, const char *path);	/* 1: connected (also already); never blocks for long */
int sock_say(struct sock *s, const char *fmt, ...);	/* one request line; 0: not sent, the socket is closed */
/* a request line with a descriptor for the daemon, or two (fd2 -1: one) (SCM_RIGHTS) */
int sock_send_fd(struct sock *s, int fd, int fd2, const char *text);
/* hands over the whole lines that have come; 0: the connection has ended */
int sock_read(struct sock *s, void (*line)(const char *line));
void sock_close(struct sock *s);

#endif
