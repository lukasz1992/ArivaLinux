/* fmt.c - fmt() and say() of pvrd and diskd instead of printf: the integer-only formatter of aliplay/daemon/pfmt.c (the
 * library's printf pulls in the soft-float code).  Output cut to n (NUL-terminated when n > 0); returns the full length.
 */
#include <stdarg.h>
#include <stddef.h>
#include <unistd.h>
#include "../aliplay/daemon/pfmt.h"
#include "fmt.h"

int vfmt(char *b, size_t n, const char *f, va_list ap)
{
	return pf_vsnprintf(b, n, f, ap);
}

int fmt(char *b, size_t n, const char *f, ...)
{
	va_list ap;
	int k;

	va_start(ap, f);
	k = pf_vsnprintf(b, n, f, ap);
	va_end(ap);
	return k;
}

/* stderr: the text and a newline */
void say(const char *f, ...)
{
	char b[320];
	va_list ap;
	int k;

	va_start(ap, f);
	k = pf_vsnprintf(b, sizeof(b) - 1, f, ap);
	va_end(ap);
	if (k > (int)sizeof(b) - 2)
		k = (int)sizeof(b) - 2;
	b[k++] = '\n';
	if (write(2, b, (size_t)k) < 0)
		return;
}
