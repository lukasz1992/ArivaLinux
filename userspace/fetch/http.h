/* http.h: HTTP and HTTPS (BearSSL), one request at a time on a connection that is kept when the server allows */
#ifndef FETCH_HTTP_H
#define FETCH_HTTP_H

#include <sys/types.h>
#define FETCH_URL_MAX	4096

struct http;

struct http_reply {
	int status, metaint;			/* metaint: ICY metadata every so many bytes */
	long long size;				/* of the whole file, also when a part of it comes; 0: not known */
	char type[64];				/* Content-Type */
	char url[FETCH_URL_MAX];		/* where the redirects led */
};

/* lets another thread stop a request: the socket in use, and that no further one may be made */
struct http_cancel {
	int fd;			/* -1: none */
	int cancelled;
};
void http_cancel(struct http_cancel *c);	/* from another thread: blocked calls return */

struct http *http_new(struct http_cancel *c);
void http_free(struct http *h);
/* sends a request and reads the header of the reply; post: JSON to send, or NULL.  0, or -1 with why in http_error() */
int http_get(struct http *h, const char *url, const char *post, int icy, struct http_reply *r);
/* the next http_get() asks for len bytes from there only (a 206 is the answer) */
void http_range(struct http *h, long long from, long long len);
ssize_t http_read(struct http *h, void *buf, size_t n);	/* of the body; 0: its end, -1: broken */
const char *http_error(const struct http *h);
/* rel, as found in a reply from base, as an address of its own */
void url_resolve(char *out, size_t size, const char *base, const char *rel);

#endif
