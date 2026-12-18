/* pfmt.c: the formatter behind printf / fprintf / snprintf in aliplayerd (see pfmt.h).  Integers, strings and
 * pointers only: flags - # 0, a width, a precision for %s (also %.*s), the lengths l ll z, the conversions d i u x X s c p %.
 * No 64-bit division (libgcc): decimal output of a 64-bit value goes in 32-bit steps. */
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "pfmt.h"

struct out {
	char *b;
	size_t n, o;			/* the buffer size; the length so far (may exceed n: then cut) */
};

static void oc(struct out *w, char c)
{
	if (w->o + 1 < w->n)
		w->b[w->o] = c;
	w->o++;
}

static unsigned div10(unsigned long long *v)
{
	unsigned long long n = *v;
	unsigned hi = (unsigned)(n >> 32), lo = (unsigned)n;
	unsigned qh = hi / 10, r = hi % 10, x, q1, q0;

	x = (r << 16) | (lo >> 16);
	q1 = x / 10;
	r = x % 10;
	x = (r << 16) | (lo & 0xFFFFU);
	q0 = x / 10;
	r = x % 10;
	*v = ((unsigned long long)qh << 32) | ((unsigned long long)q1 << 16) | q0;
	return r;
}

/* a number: digits in base 10 or 16, then the padding of the width (left or right, with zeros or spaces) */
static void onum(struct out *w, unsigned long long v, int neg, int base, int upper, int alt, int left, int zero,
		 int width)
{
	char d[24];
	const char *hex = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	int k = 0, len, pad;

	if (base == 10) {
		do
			d[k++] = (char)('0' + div10(&v));
		while (v);
	} else {
		do {
			d[k++] = hex[(unsigned)v & 15];
			v >>= 4;
		} while (v);
	}
	len = k + (neg ? 1 : 0) + (alt ? 2 : 0);
	pad = width > len ? width - len : 0;
	if (!left && !zero)
		while (pad--)
			oc(w, ' ');
	if (neg)
		oc(w, '-');
	if (alt) {
		oc(w, '0');
		oc(w, upper ? 'X' : 'x');
	}
	if (!left && zero)
		while (pad--)
			oc(w, '0');
	while (k)
		oc(w, d[--k]);
	if (left)
		while (pad--)
			oc(w, ' ');
}

int pf_vsnprintf(char *b, size_t n, const char *f, va_list ap)
{
	struct out w = { b, n, 0 };

	for (; *f; f++) {
		int left = 0, zero = 0, alt = 0, width = 0, prec = -1, lng = 0;
		unsigned long long v;
		int neg = 0;

		if (*f != '%') {
			oc(&w, *f);
			continue;
		}
		for (f++;; f++) {
			if (*f == '-')
				left = 1;
			else if (*f == '0')
				zero = 1;
			else if (*f == '#')
				alt = 1;
			else
				break;
		}
		while (*f >= '0' && *f <= '9')
			width = width * 10 + (*f++ - '0');
		if (*f == '.') {
			prec = 0;
			if (*++f == '*') {		/* %.*s: the precision is an argument */
				prec = va_arg(ap, int);
				f++;
			} else {
				for (; *f >= '0' && *f <= '9'; f++)
					prec = prec * 10 + (*f - '0');
			}
		}
		for (;; f++) {			/* l = 1, ll = 2, z = 1 (size_t is 32 bits here) */
			if (*f == 'l')
				lng++;
			else if (*f == 'z')
				lng = 1;
			else
				break;
		}
		switch (*f) {
		case 's': {
			const char *s = va_arg(ap, const char *);
			int len = 0, pad;

			if (!s)
				s = "(null)";
			while (s[len] && (prec < 0 || len < prec))
				len++;
			pad = width > len ? width - len : 0;
			if (!left)
				while (pad--)
					oc(&w, ' ');
			for (int i = 0; i < len; i++)
				oc(&w, s[i]);
			if (left)
				while (pad--)
					oc(&w, ' ');
			break;
		}
		case 'c':
			oc(&w, (char)va_arg(ap, int));
			break;
		case 'd':
		case 'i': {
			long long sv = lng >= 2 ? va_arg(ap, long long) : lng ? (long long)va_arg(ap, long) : va_arg(ap, int);

			neg = sv < 0;
			v = neg ? 0ULL - (unsigned long long)sv : (unsigned long long)sv;
			onum(&w, v, neg, 10, 0, 0, left, zero && !left, width);
			break;
		}
		case 'u':
			v = lng >= 2 ? va_arg(ap, unsigned long long) : lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
			onum(&w, v, 0, 10, 0, 0, left, zero && !left, width);
			break;
		case 'x':
		case 'X':
			v = lng >= 2 ? va_arg(ap, unsigned long long) : lng ? va_arg(ap, unsigned long) : va_arg(ap, unsigned);
			onum(&w, v, 0, 16, *f == 'X', alt && v, left, zero && !left, width);
			break;
		case 'p':
			onum(&w, (uintptr_t)va_arg(ap, void *), 0, 16, 0, 1, left, 0, width);
			break;
		case '%':
			oc(&w, '%');
			break;
		case 0:				/* a lone '%' at the end */
			f--;
			break;
		default:
			oc(&w, '%');
			oc(&w, *f);
			break;
		}
	}
	if (n)
		b[w.o < n ? w.o : n - 1] = 0;
	return (int)w.o;
}

int pf_snprintf(char *b, size_t n, const char *f, ...)
{
	va_list ap;
	int k;

	va_start(ap, f);
	k = pf_vsnprintf(b, n, f, ap);
	va_end(ap);
	return k;
}

/* the stream is stdout (1), stderr (2), or what fileno() says; the text goes out in one write() (or more, for a
   long one, in pieces of the 512-byte buffer: no line of the player is longer) */
static int to_fd(int fd, const char *f, va_list ap)
{
	char b[512];
	int k = pf_vsnprintf(b, sizeof(b), f, ap);
	int len = k < (int)sizeof(b) ? k : (int)sizeof(b) - 1;
	int o = 0;

	while (o < len) {
		ssize_t r = write(fd, b + o, (size_t)(len - o));

		if (r <= 0)
			break;
		o += (int)r;
	}
	return k;
}

int pf_printf(const char *f, ...)
{
	va_list ap;
	int k;

	va_start(ap, f);
	k = to_fd(1, f, ap);
	va_end(ap);
	return k;
}

int pf_fprintf(FILE *fp, const char *f, ...)
{
	va_list ap;
	int k;

	va_start(ap, f);
	k = to_fd(fp == stderr ? 2 : fp == stdout ? 1 : fileno(fp), f, ap);
	va_end(ap);
	return k;
}
