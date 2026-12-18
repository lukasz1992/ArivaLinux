/* fmt.c - pvrd's formatter instead of printf (the size of the binary: the library's printf pulls in the soft-float code).
 * Integer only: %s %c %d %u %llu %x with an optional 0 flag and width (%04x), %%; output cut to n (NUL-terminated when
 * n > 0); returns the full length.  No 64-bit division (libgcc): decimal output goes in 32-bit steps.
 */
#include <stdarg.h>
#include <stddef.h>
#include <unistd.h>
#include "fmt.h"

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

static void ou(struct out *w, unsigned long long v)
{
	char d[24];
	int k = 0;

	do
		d[k++] = (char)('0' + div10(&v));
	while (v);
	while (k)
		oc(w, d[--k]);
}

static void ox(struct out *w, unsigned v, int zero, int width)
{
	char d[8];
	int k = 0;

	do {
		d[k++] = "0123456789abcdef"[v & 15];
		v >>= 4;
	} while (v);
	while (width > k && width--)
		oc(w, zero ? '0' : ' ');
	while (k)
		oc(w, d[--k]);
}

int vfmt(char *b, size_t n, const char *f, va_list ap)
{
	struct out w = { b, n, 0 };

	for (; *f; f++) {
		int zero = 0, width = 0;

		if (*f != '%') {
			oc(&w, *f);
			continue;
		}
		f++;
		if (*f == '0') {
			zero = 1;
			f++;
		}
		while (*f >= '0' && *f <= '9')
			width = width * 10 + (*f++ - '0');
		switch (*f) {
		case 's': {
			const char *s = va_arg(ap, const char *);

			for (s = s ? s : "(null)"; *s; s++)
				oc(&w, *s);
			break;
		}
		case 'c':
			oc(&w, (char)va_arg(ap, int));
			break;
		case 'd': {
			int v = va_arg(ap, int);

			if (v < 0) {
				oc(&w, '-');
				ou(&w, 0U - (unsigned)v);
			} else {
				ou(&w, (unsigned)v);
			}
			break;
		}
		case 'u':
			ou(&w, va_arg(ap, unsigned int));
			break;
		case 'x':
			ox(&w, va_arg(ap, unsigned int), zero, width);
			break;
		case 'l':				/* only %llu */
			if (f[1] == 'l' && f[2] == 'u') {
				f += 2;
				ou(&w, va_arg(ap, unsigned long long));
			} else {
				oc(&w, '%');
				oc(&w, 'l');
			}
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

int fmt(char *b, size_t n, const char *f, ...)
{
	va_list ap;
	int k;

	va_start(ap, f);
	k = vfmt(b, n, f, ap);
	va_end(ap);
	return k;
}

/* stderr: the text and a newline */
void say(const char *f, ...)
{
	char b[256];
	va_list ap;
	int k;

	va_start(ap, f);
	k = vfmt(b, sizeof(b) - 1, f, ap);
	va_end(ap);
	if (k > (int)sizeof(b) - 2)
		k = (int)sizeof(b) - 2;
	b[k++] = '\n';
	if (write(2, b, (size_t)k) < 0)
		return;
}
