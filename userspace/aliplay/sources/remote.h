/* remote.h: a file that is somewhere in the network (remote.c) */
#ifndef ALIPLAY_SOURCES_REMOTE_H
#define ALIPLAY_SOURCES_REMOTE_H

#include <stdint.h>
#include <sys/types.h>

int remote_is(int fd);				/* the descriptor of a stream is the way to such a file */
void remote_use(int fd);			/* before a source is opened: its file is reached by fd; -1: a plain file */
int64_t remote_size(int fd);			/* of any file; -1: not known */
/* pread() for a file of either kind; index: a table is read, not what is played.  All or nothing for a remote one */
ssize_t remote_pread(int fd, void *buf, size_t n, off_t off, int index);

#endif
