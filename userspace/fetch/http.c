/* http.c: see http.h.  TLS 1.2 kept small: ECDHE with ChaCha20-Poly1305 (cheap without crypto hardware) or
 * AES-128-GCM where the server allows.  Certificates are NOT checked
 * (only the server's public key is taken from them): the link is private from a listener, not proof against someone
 * who can answer in the server's place.  What comes this way is public streams and channel lists. */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#include <bearssl.h>
#include "tlshw.h"
#include "http.h"

#define AGENT "Mozilla/5.0 (Linux) fetch/1"

/* a certificate "validator" that only reads the server's key out of the first certificate */
struct nocheck {
	const br_x509_class *vtable;
	br_x509_decoder_context dc;
	unsigned int n;
};

static void nc_chain(const br_x509_class **c, const char *name)
{
	(void)name;
	((struct nocheck *)c)->n = 0;
}

static void nc_cert(const br_x509_class **c, uint32_t length)
{
	struct nocheck *x = (struct nocheck *)c;

	(void)length;
	if (!x->n)
		br_x509_decoder_init(&x->dc, NULL, NULL);
}

static void nc_append(const br_x509_class **c, const unsigned char *p, size_t len)
{
	struct nocheck *x = (struct nocheck *)c;

	if (!x->n)
		br_x509_decoder_push(&x->dc, p, len);
}

static void nc_end(const br_x509_class **c)
{
	((struct nocheck *)c)->n++;
}

static unsigned nc_done(const br_x509_class **c)
{
	return br_x509_decoder_get_pkey(&((struct nocheck *)c)->dc) ? 0 : BR_ERR_X509_NOT_TRUSTED;
}

static const br_x509_pkey *nc_key(const br_x509_class *const *c, unsigned *usages)
{
	if (usages)
		*usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
	return br_x509_decoder_get_pkey(&((struct nocheck *)c)->dc);
}

static const br_x509_class nocheck_class = {
	sizeof(struct nocheck), nc_chain, nc_cert, nc_append, nc_end, nc_done, nc_key
};

struct http {
	struct http_cancel *cancel;
	int fd, tls;
	int ended;			/* the other side has closed the connection (no error, no timeout) */
	int any_suite;			/* this server would not take the fastest suites */
	br_ssl_client_context sc;
	struct nocheck xc;
	br_sslio_context io;
	unsigned char iobuf[BR_SSL_BUFSIZE_MONO + 32];
	char host[256], port[8];
	const char *err;
	/* the reply being read */
	long long left;				/* of the body or of the chunk; -1: until the end */
	int chunked, keep, done;
	int n, at;
	char buf[4096];
	long long from, len;			/* http_range(), for one http_get(); len 0: none */
	char line[FETCH_URL_MAX + 64];		/* of request(): too large for its thread's stack */
};

/* a socket's number is not reused while somebody may shut it down */
static pthread_mutex_t socks = PTHREAD_MUTEX_INITIALIZER;

static void watch(struct http *h, int fd)
{
	pthread_mutex_lock(&socks);
	h->cancel->fd = fd;
	if (fd >= 0 && h->cancel->cancelled)
		shutdown(fd, SHUT_RDWR);
	pthread_mutex_unlock(&socks);
}

void http_cancel(struct http_cancel *c)
{
	pthread_mutex_lock(&socks);
	c->cancelled = 1;
	if (c->fd >= 0)
		shutdown(c->fd, SHUT_RDWR);
	pthread_mutex_unlock(&socks);
}

struct http *http_new(struct http_cancel *c)
{
	struct http *h = calloc(1, sizeof(*h));

	if (h) {
		h->fd = -1;
		h->cancel = c;
	}
	return h;
}

static void drop(struct http *h)
{
	if (h->fd >= 0) {
		watch(h, -1);
		close(h->fd);
	}
	h->fd = -1;
}

void http_free(struct http *h)
{
	if (h) {
		drop(h);
		free(h);
	}
}

const char *http_error(const struct http *h)
{
	return h->err ? h->err : "network error";
}

static int sock_read(void *c, unsigned char *p, size_t n)
{
	struct http *h = c;
	ssize_t r;

	do
		r = recv(h->fd, p, n, 0);
	while (r < 0 && errno == EINTR);
	h->ended = !r;
	return r > 0 ? (int)r : -1;
}

static int sock_write(void *c, const unsigned char *p, size_t n)
{
	ssize_t r;

	do
		r = send(*(int *)c, p, n, MSG_NOSIGNAL);
	while (r < 0 && errno == EINTR);
	return r > 0 ? (int)r : -1;
}

static int dial(struct http *h, const char *host, const char *port)
{
	struct addrinfo hint = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *all, *a;
	struct timeval tv = { 15, 0 };

	if (getaddrinfo(host, port, &hint, &all)) {
		h->err = "unknown host";
		return -1;
	}
	for (a = all; a && h->fd < 0 && !h->cancel->cancelled; a = a->ai_next) {
		int fd = socket(a->ai_family, a->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		struct pollfd p = { .fd = fd, .events = POLLOUT };
		int e = 0;
		socklen_t len = sizeof(e);

		if (fd < 0)
			break;
		watch(h, fd);
		if ((connect(fd, a->ai_addr, a->ai_addrlen) && errno != EINPROGRESS) || poll(&p, 1, 8000) != 1 ||
		    getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &len) || e) {
			watch(h, -1);
			close(fd);
			continue;
		}
		fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		{
			int room = 128 * 1024;		/* the data waits here while a record is decrypted */

			setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &room, sizeof(room));
		}
		h->fd = fd;
	}
	freeaddrinfo(all);
	if (h->fd < 0)
		h->err = "no connection";
	return h->fd < 0 ? -1 : 0;
}

/*
 * Speed comes first here (nothing secret is sent). AES and SHA are done by the
 * DSC engine (tlshw.c), so the AES-CBC suites are by far the fastest; but a
 * server has its own order of preference, so they are offered alone first and
 * the rest only to a server that turned them down. There is no software AES.
 */
#define FIRST_SUITES	6	/* the ones the engine does all of */
static void tls_profile(br_ssl_client_context *sc, int any_suite)
{
	static const uint16_t suites[] = {
		BR_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA, BR_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA,
		BR_TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA256, BR_TLS_ECDHE_RSA_WITH_AES_128_CBC_SHA256,
		BR_TLS_ECDHE_ECDSA_WITH_AES_256_CBC_SHA, BR_TLS_ECDHE_RSA_WITH_AES_256_CBC_SHA,
		/* only in the second try */
		BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
		BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384, BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
		BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256, BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256
	};

	br_ssl_client_zero(sc);
	br_ssl_engine_set_versions(&sc->eng, BR_TLS12, BR_TLS12);
	br_ssl_engine_set_suites(&sc->eng, suites, any_suite ? sizeof(suites) / sizeof(suites[0]) : FIRST_SUITES);
	br_ssl_engine_set_hash(&sc->eng, br_sha1_ID, &br_sha1_vtable);		/* only its size is used */
	br_ssl_engine_set_hash(&sc->eng, br_sha256_ID, &br_sha256_vtable);
	br_ssl_engine_set_prf_sha256(&sc->eng, &br_tls12_sha256_prf);
	br_ssl_engine_set_hash(&sc->eng, br_sha384_ID, &br_sha384_vtable);	/* for AES-256-GCM */
	br_ssl_engine_set_prf_sha384(&sc->eng, &br_tls12_sha384_prf);
	br_ssl_engine_set_ec(&sc->eng, &br_ec_all_m31);	/* P-384: certificates of some CDNs */
	br_ssl_engine_set_rsavrfy(&sc->eng, br_rsa_i31_pkcs1_vrfy);
	br_ssl_engine_set_ecdsa(&sc->eng, br_ecdsa_i31_vrfy_asn1);
	br_ssl_engine_set_cbc(&sc->eng, &tlshw_in_cbc, &tlshw_out_cbc);
	br_ssl_engine_set_aes_ctr(&sc->eng, &tlshw_ctr);
	br_ssl_engine_set_ghash(&sc->eng, br_ghash_ctmul);		/* 4Kc: half the multiplications of ctmul32 */
	br_ssl_engine_set_gcm(&sc->eng, &br_sslrec_in_gcm_vtable, &br_sslrec_out_gcm_vtable);
	br_ssl_engine_set_chacha20(&sc->eng, br_chacha20_ct_run);
	br_ssl_engine_set_poly1305(&sc->eng, br_poly1305_ctmul_run);
	br_ssl_engine_set_chapol(&sc->eng, &br_sslrec_in_chapol_vtable, &br_sslrec_out_chapol_vtable);
}

static int tls_start(struct http *h)
{
	unsigned char seed[32];
	int f = open("/dev/urandom", O_RDONLY | O_CLOEXEC);

	if (f < 0 || read(f, seed, sizeof(seed)) != sizeof(seed)) {
		if (f >= 0)
			close(f);
		h->err = "no random numbers";
		return -1;
	}
	close(f);
	tls_profile(&h->sc, h->any_suite);
	h->xc.vtable = &nocheck_class;
	br_ssl_engine_set_x509(&h->sc.eng, &h->xc.vtable);
	/* a CBC record's data (5 of header, 16 of IV in front) on a cache line: the engine then needs no copy */
	br_ssl_engine_set_buffer(&h->sc.eng, h->iobuf + (-(uintptr_t)(h->iobuf + 21) & 31), BR_SSL_BUFSIZE_MONO, 0);
	br_ssl_engine_inject_entropy(&h->sc.eng, seed, sizeof(seed));
	if (!br_ssl_client_reset(&h->sc, h->host, 0)) {
		h->err = "TLS";
		return -1;
	}
	br_sslio_init(&h->io, &h->sc.eng, sock_read, h, sock_write, &h->fd);
	return 0;
}

/* 0: closed by the other side; -1: broken, or nothing for too long */
static ssize_t raw_read(struct http *h, void *p, size_t n)
{
	int r;

	if (h->tls)
		r = br_sslio_read(&h->io, p, n);
	else
		r = sock_read(h, p, n);
	/* (many servers close without TLS's own goodbye) */
	return r < 0 && (h->ended || (h->tls && !br_ssl_engine_last_error(&h->sc.eng))) ? 0 : r;
}

static int raw_write(struct http *h, const void *p, size_t n)
{
	if (h->tls)
		return br_sslio_write_all(&h->io, p, n) ? -1 : 0;
	while (n) {
		int r = sock_write(&h->fd, p, n);

		if (r < 0)
			return -1;
		p = (const char *)p + r;
		n -= r;
	}
	return 0;
}

static int more(struct http *h)
{
	ssize_t r = raw_read(h, h->buf, sizeof(h->buf));

	h->at = 0;
	h->n = r > 0 ? (int)r : 0;
	return h->n > 0;
}

/* a header line without its CR LF; 0: the connection ended */
static int get_line(struct http *h, char *line, size_t size)
{
	size_t n = 0;

	for (;;) {
		char c;

		if (h->at == h->n && !more(h))
			return 0;
		c = h->buf[h->at++];
		if (c == '\n')
			break;
		if (c != '\r' && n + 1 < size)
			line[n++] = c;
	}
	line[n] = 0;
	return 1;
}

/* "http[s]://host[:port]/path" */
static int split(const char *url, int *tls, char *host, char *port, const char **path)
{
	const char *p, *end, *colon = NULL;

	if (!strncasecmp(url, "http://", 7))
		*tls = 0, p = url + 7;
	else if (!strncasecmp(url, "https://", 8))
		*tls = 1, p = url + 8;
	else
		return -1;
	for (end = p; *end && *end != '/' && *end != '?'; end++)
		if (*end == ':')
			colon = end;
		else if (*end == '@')		/* "user:pass@": not sent */
			p = end + 1, colon = NULL;
	if ((size_t)((colon ? colon : end) - p) >= 256)
		return -1;
	snprintf(host, 256, "%.*s", (int)((colon ? colon : end) - p), p);
	if (colon)
		snprintf(port, 8, "%.*s", (int)(end - colon - 1), colon + 1);
	else
		strcpy(port, *tls ? "443" : "80");
	*path = end;
	return 0;
}

/* "a/b/../c" -> "a/c" in the path of a URL, in place (the query is left alone) */
static void squeeze(char *url)
{
	char *p = strstr(url, "://"), *root, *end, *in, *out;

	if (!p || !(root = strchr(p + 3, '/')))
		return;
	end = root + strcspn(root, "?#");
	for (in = out = root; in < end;) {
		size_t n = 1 + strcspn(in + 1, "/?#");		/* "/segment" */

		if (n == 2 && in[1] == '.') {
			;
		} else if (n == 3 && in[1] == '.' && in[2] == '.') {
			while (out > root && *--out != '/')
				;
		} else {
			memmove(out, in, n);
			out += n;
			in += n;
			continue;
		}
		in += n;
		if (in == end)		/* a trailing "." or "..": the directory */
			*out++ = '/';
	}
	memmove(out, end, strlen(end) + 1);
}

/* a relative Location against the URL it came from */
static void resolve(char *out, size_t size, const char *base, const char *rel)
{
	const char *p = strstr(base, "://"), *cut, *scheme = strstr(rel, "://");

	/* absolute only with a scheme in front: "://" may as well be in a query */
	if ((scheme && scheme < rel + strcspn(rel, "/?#")) || !p) {
		snprintf(out, size, "%s", rel);
		return;
	}
	p += 3;
	if (rel[0] == '/' && rel[1] == '/') {
		snprintf(out, size, "%.*s%s", (int)(p - 2 - base), base, rel);
		return;
	}
	if (rel[0] == '?' || rel[0] == '#') {	/* the same path with another query */
		cut = p + strcspn(p, rel[0] == '?' ? "?#" : "#");
		snprintf(out, size, "%.*s%s", (int)(cut - base), base, rel);
		return;
	}
	if (rel[0] == '/') {
		cut = p + strcspn(p, "/?");
	} else {
		const char *q = p + strcspn(p, "?"), *s = q;

		while (s > p && s[-1] != '/')
			s--;
		cut = s > p ? s : q;
	}
	snprintf(out, size, "%.*s%s%s", (int)(cut - base), base,
		 rel[0] != '/' && cut[-1] != '/' ? "/" : "", rel);
}

void url_resolve(char *out, size_t size, const char *base, const char *rel)
{
	resolve(out, size, base, rel);
	squeeze(out);
}

/* the path as it goes into the request line: blanks and bytes outside ASCII as %XX, no fragment */
static void escape(char *out, size_t size, const char *s)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t n = 0;

	for (; *s && *s != '#' && n + 4 < size; s++) {
		unsigned char c = *s;

		if (c <= ' ' || c >= 0x7F) {
			out[n++] = '%';
			out[n++] = hex[c >> 4];
			out[n++] = hex[c & 15];
		} else {
			out[n++] = c;
		}
	}
	out[n] = 0;
}

static int request(struct http *h, const char *url, const char *post, int icy, struct http_reply *r, char *location)
{
	char *line = h->line;
	char host[256], port[8];
	const char *path;
	int tls, reused, n;
	size_t size = FETCH_URL_MAX + 640;
	char *req, *target;
	int lines = 0;

	if (split(url, &tls, host, port, &path)) {
		h->err = "not an http address";
		return -1;
	}
again:		/* (not a call of its own: the thread's stack is small and `line` is not) */
	reused = h->fd >= 0 && h->keep && h->done && tls == h->tls && !strcasecmp(host, h->host) && !strcmp(port, h->port);
	if (!reused) {
		drop(h);
		if (strcasecmp(host, h->host) || strcmp(port, h->port))
			h->any_suite = 0;
		h->tls = tls;
		snprintf(h->host, sizeof(h->host), "%s", host);
		snprintf(h->port, sizeof(h->port), "%s", port);
		if (dial(h, host, port) || (tls && tls_start(h)))
			return -1;
	}
	h->n = h->at = 0;
	h->done = 0;
	req = malloc(size + FETCH_URL_MAX);
	if (!req)
		return -1;
	target = req + size;
	escape(target, FETCH_URL_MAX, path);
	n = snprintf(req, size, "%s %s%s HTTP/1.1\r\nHost: %s%s%s\r\nUser-Agent: " AGENT "\r\nAccept: */*\r\n%s",
		     post ? "POST" : "GET", *target == '/' ? "" : "/", target, host,
		     strcmp(port, tls ? "443" : "80") ? ":" : "", strcmp(port, tls ? "443" : "80") ? port : "", icy ? "Icy-MetaData: 1\r\n" : "");
	if (post && n < (int)size)
		n += snprintf(req + n, size - n, "Content-Type: application/json\r\nContent-Length: %zu\r\n",
			      strlen(post));
	if (h->len && n < (int)size)
		n += snprintf(req + n, size - n, "Range: bytes=%lld-%lld\r\n", h->from, h->from + h->len - 1);
	if (n < (int)size)
		n += snprintf(req + n, size - n, "\r\n");
	if (n >= (int)size || raw_write(h, req, n) || (post && raw_write(h, post, strlen(post))) ||
	    (tls && br_sslio_flush(&h->io)) || !get_line(h, line, sizeof(h->line))) {
		free(req);
		drop(h);
		if (reused)		/* the server closed the kept connection meanwhile */
			goto again;
		/* nothing with the fast suites alone: once more with the whole list. Some servers close the
		 * connection without an alert, so the engine's error says nothing */
		if (tls && !h->any_suite) {
			h->any_suite = 1;
			goto again;
		}
		h->err = tls && br_ssl_engine_last_error(&h->sc.eng) ? "TLS failed" : "no reply";
		return -1;
	}
	free(req);
	memset(r, 0, sizeof(*r));
	location[0] = 0;
	{
		const char *sp = strchr(line, ' ');

		r->status = sp ? atoi(sp + 1) : 0;
	}
	h->left = -1;
	h->chunked = 0;
	h->keep = !strncmp(line, "HTTP/1.1", 8);
	for (;;) {
		char *v;

		if (++lines > 200 || !get_line(h, line, sizeof(h->line))) {
			drop(h);
			h->err = "no reply";
			return -1;
		}
		if (!line[0])
			break;
		if (!(v = strchr(line, ':')))
			continue;
		*v++ = 0;
		while (*v == ' ')
			v++;
		if (!strcasecmp(line, "content-length"))
			h->left = atoll(v), r->size = r->size ? r->size : h->left;
		else if (!strcasecmp(line, "content-range") && strchr(v, '/'))
			r->size = atoll(strchr(v, '/') + 1);
		else if (!strcasecmp(line, "transfer-encoding") && strcasestr(v, "chunked"))
			h->chunked = 1;
		else if (!strcasecmp(line, "connection") && strcasestr(v, "close"))
			h->keep = 0;
		else if (!strcasecmp(line, "content-type"))
			snprintf(r->type, sizeof(r->type), "%s", v);
		else if (!strcasecmp(line, "location"))
			snprintf(location, FETCH_URL_MAX, "%s", v);
		else if (!strcasecmp(line, "icy-metaint"))
		{
			int m = atoi(v);

			r->metaint = m > 0 && m <= 1 << 24 ? m : 0;
		}
	}
	if (h->chunked)
		h->left = 0;
	return 0;
}

int http_get(struct http *h, const char *url, const char *post, int icy, struct http_reply *r)
{
	char *now = malloc(FETCH_URL_MAX * 3), *location, *next;
	int i, rc = -1;

	if (!now) {
		h->len = 0;
		return -1;
	}
	location = now + FETCH_URL_MAX;
	next = location + FETCH_URL_MAX;
	snprintf(now, FETCH_URL_MAX, "%s", url);
	h->err = NULL;
	for (i = 0; i < 6; i++) {
		if (request(h, now, post, icy, r, location))
			break;
		if (r->status < 300 || r->status > 399 || !location[0]) {
			snprintf(r->url, sizeof(r->url), "%s", now);
			rc = 0;
			break;
		}
		url_resolve(next, FETCH_URL_MAX, now, location);
		strcpy(now, next);
		drop(h);
		if (r->status == 303)
			post = NULL;
		h->err = "too many redirects";
	}
	free(now);
	h->len = 0;
	return rc;
}

void http_range(struct http *h, long long from, long long len)
{
	h->from = from;
	h->len = len;
}

static ssize_t take(struct http *h, void *out, size_t n)
{
	if (h->at < h->n) {
		if (n > (size_t)(h->n - h->at))
			n = h->n - h->at;
		memcpy(out, h->buf + h->at, n);
		h->at += n;
		return n;
	}
	return raw_read(h, out, n);
}

ssize_t http_read(struct http *h, void *out, size_t n)
{
	ssize_t r;

	if (h->done || h->fd < 0)
		return 0;
	if (h->chunked && !h->left) {
		char line[32];
		int k = 0;

		do
			if (++k > 4 || !get_line(h, line, sizeof(line)))
				goto broken;
		while (!line[0]);
		if (!isxdigit((unsigned char)line[0]))	/* not a size: not the end of the body either */
			goto broken;
		h->left = strtoll(line, NULL, 16);
		if (h->left < 0 || h->left > 0x40000000)
			goto broken;
		if (!h->left) {
			for (k = 0; k < 100 && get_line(h, line, sizeof(line)) && line[0]; k++)
				;
			h->done = 1;
			return 0;
		}
	}
	if (!h->left) {
		h->done = 1;
		return 0;
	}
	if (h->left > 0 && (long long)n > h->left)
		n = h->left;
	r = take(h, out, n);
	if (r <= 0) {
		h->keep = 0;
		h->done = 1;
		return h->left < 0 ? r : -1;
	}
	if (h->left > 0) {
		h->left -= r;
		if (!h->left && !h->chunked)
			h->done = 1;
	}
	return r;
broken:
	h->keep = 0;
	h->done = 1;
	h->left = 0;
	return -1;
}
