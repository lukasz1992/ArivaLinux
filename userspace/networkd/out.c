/* out: formatted output without stdio (see out.h) */
#include <string.h>
#include <unistd.h>
#include "../aliplay/daemon/pfmt.h"
#include "out.h"

int fmt_vsn(char *dst, size_t n, const char *fmt, va_list ap)
{
	int l = pf_vsnprintf(dst, n, fmt, ap);

	return l < (int)n ? l : n ? (int)n - 1 : 0;
}

int fmt_sn(char *dst, size_t n, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = fmt_vsn(dst, n, fmt, ap);
	va_end(ap);
	return r;
}

static void line(int fd, const char *fmt, va_list ap)
{
	char b[256];
	int l = fmt_vsn(b, sizeof(b), fmt, ap);

	if (write(fd, b, (size_t)l) < 0)
		return;
}

void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	line(1, fmt, ap);
	va_end(ap);
}

void warn(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	line(2, fmt, ap);
	va_end(ap);
}

void out_init(struct out *o, int fd)
{
	o->fd = fd;
	o->err = 0;
	o->n = 0;
}

int out_flush(struct out *o)
{
	unsigned int done = 0;

	while (done < o->n) {
		ssize_t r = write(o->fd, o->buf + done, o->n - done);

		if (r <= 0) {
			o->err = 1;
			break;
		}
		done += (unsigned int)r;
	}
	o->n = 0;
	return o->err ? -1 : 0;
}

void out_fmt(struct out *o, const char *fmt, ...)
{
	char b[256];
	va_list ap;
	int l;

	va_start(ap, fmt);
	l = fmt_vsn(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (o->n + (unsigned int)l > sizeof(o->buf))
		out_flush(o);
	memcpy(o->buf + o->n, b, (size_t)l);
	o->n += (unsigned int)l;
}

long parse_num(const char *s)
{
	unsigned long v = 0;
	unsigned int base = 10, d;

	if (!s || !*s)
		return -1;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16;
		s += 2;
		if (!*s)
			return -1;
	} else if (s[0] == '0' && s[1]) {
		base = 8;
	}
	for (; *s; s++) {
		if (*s >= '0' && *s <= '9')
			d = (unsigned int)(*s - '0');
		else if (*s >= 'a' && *s <= 'f')
			d = (unsigned int)(*s - 'a' + 10);
		else if (*s >= 'A' && *s <= 'F')
			d = (unsigned int)(*s - 'A' + 10);
		else
			return -1;
		if (d >= base || v > 0x7FFFFFFFUL / base)
			return -1;
		v = v * base + d;
	}
	return (long)v;
}

void ctl_quote(char *d, const char *s)
{
	static const char hex[] = "0123456789abcdef";
	const unsigned char *u = (const unsigned char *)s;

	*d++ = '"';
	for (; *u; u++) {
		if (*u == '"' || *u == '\\') {
			*d++ = '\\';
			*d++ = (char)*u;
		} else if (*u >= 0x20 && *u < 0x7F) {
			*d++ = (char)*u;
		} else {
			*d++ = '\\';
			*d++ = 'x';
			*d++ = hex[*u >> 4];
			*d++ = hex[*u & 15];
		}
	}
	*d++ = '"';
	*d = 0;
}
