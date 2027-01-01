/* remote.h: a file in the network read by the player piece by piece: the messages between aliplayerd
 * (aliplay/sources/remote.c) and fetch (fetch/remote.c) on a SOCK_SEQPACKET pair, each one packet */
#ifndef FETCH_REMOTE_H
#define FETCH_REMOTE_H

#include <stddef.h>
#include <stdint.h>

#define REMOTE_MAX	3584		/* bytes in one reply: with its header and the kernel's it fits in a page */

enum { REMOTE_SIZE, REMOTE_INDEX, REMOTE_DATA };	/* how long the file is; a table; what is played */

struct remote_ask {
	int64_t off;
	uint32_t n, kind;
};
struct remote_reply {			/* the bytes follow */
	int64_t off, size;
	uint32_t asked, kind;
	int32_t n, zero;		/* n: the bytes; -1: they cannot be had */
};

/* ---- fetch's side ---- */
struct http;
struct http_cancel;
struct remote_job {
	struct http *http;		/* its reply is the file from the start, `have` bytes of it already in buf */
	struct http_cancel *net, *net2;
	const char *url, *first;	/* where the redirects led; what was asked for */
	int64_t size;
	int sock;
	void (*tell)(void *of, const char *what, const char *text);	/* from two threads */
	void *of;
	void *(*block_get)(void);	/* 64 KiB each */
	void (*block_put)(void *);
};
/* until the player closes its end; NULL, or why it could not go on */
const char *remote_run(struct remote_job *j, uint8_t *buf, size_t size, size_t have);

#endif
