/* out: formatted output without stdio (see out.h) */
#include <string.h>
#include <unistd.h>
#include "out.h"

struct sink {
	char *p;
	size_t n, len;		/* room (without the terminator), length so far */
};

static void put(struct sink *s, char c)
{
	if (s->len < s->n)
		s->p[s->len] = c;
	s->len++;
}

/* unsigned 32-bit to text in width (pad ' ' or '0'; left: left-aligned), optional minus sign */
static void num(struct sink *s, unsigned int v, unsigned int base, int neg, unsigned int width, char pad, int left)
{
	char t[12];
	unsigned int i = 0, len;

	do {
		unsigned int d = v % base;

		t[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= base;
	} while (v);
	if (left) {
		len = i + (neg ? 1u : 0u);
		if (neg)
			put(s, '-');
		while (i)
			put(s, t[--i]);
		for (; width > len; width--)
			put(s, ' ');
		return;
	}
	if (neg && pad == '0')
		put(s, '-');
	for (; width > i + (neg ? 1u : 0u); width--)
		put(s, pad);
	if (neg && pad != '0')
		put(s, '-');
	while (i)
		put(s, t[--i]);
}

int fmt_vsn(char *dst, size_t n, const char *fmt, va_list ap)
{
	struct sink s = { dst, n ? n - 1 : 0, 0 };

	for (; *fmt; fmt++) {
		unsigned int width = 0;
		char pad = ' ';
		int left = 0;

		if (*fmt != '%') {
			put(&s, *fmt);
			continue;
		}
		fmt++;
		for (;; fmt++) {
			if (*fmt == '-')
				left = 1;
			else if (*fmt == '0')
				pad = '0';
			else
				break;
		}
		while (*fmt >= '0' && *fmt <= '9')
			width = width * 10 + (unsigned int)(*fmt++ - '0');
		while (*fmt == 'l')
			fmt++;
		switch (*fmt) {
		case 'd':
		case 'i': {
			int v = va_arg(ap, int);

			num(&s, v < 0 ? 0u - (unsigned int)v : (unsigned int)v, 10, v < 0, width, pad, left);
			break;
		}
		case 'u':
			num(&s, va_arg(ap, unsigned int), 10, 0, width, pad, left);
			break;
		case 'x':
			num(&s, va_arg(ap, unsigned int), 16, 0, width, pad, left);
			break;
		case 'c':
			put(&s, (char)va_arg(ap, int));
			break;
		case 's': {
			const char *t = va_arg(ap, const char *);
			size_t l = strlen(t ? t : "(null)");

			for (; !left && width > l; width--)
				put(&s, ' ');
			for (t = t ? t : "(null)"; *t; t++)
				put(&s, *t);
			for (; left && width > l; width--)
				put(&s, ' ');
			break;
		}
		case '%':
			put(&s, '%');
			break;
		case 0:
			fmt--;
			break;
		default:		/* unknown: shown as is */
			put(&s, '%');
			put(&s, *fmt);
		}
	}
	if (n)
		dst[s.len < s.n ? s.len : s.n] = 0;
	return (int)(s.len < s.n ? s.len : s.n);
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
