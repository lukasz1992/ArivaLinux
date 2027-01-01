/* fmt.c: see fmt.h */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

static int blank(char c)
{
	return c == ' ' || (c >= '\t' && c <= '\r');
}

int app_sscanf(const char *s, const char *f, ...)
{
	va_list ap;
	int n = 0;

	va_start(ap, f);
	while (*f) {
		unsigned long v = 0;
		int width = 0, lng = 0, neg = 0;
		char *out, stop;

		if (blank(*f)) {
			while (blank(*s))
				s++;
			f++;
			continue;
		}
		if (*f != '%') {
			if (*s++ != *f++)
				break;
			continue;
		}
		for (f++; *f >= '0' && *f <= '9'; f++)
			width = width * 10 + *f - '0';
		for (; *f == 'l'; f++)
			lng = 1;
		switch (*f++) {
		case 'd':
		case 'u':
			while (blank(*s))
				s++;
			if (*s == '-' || *s == '+')
				neg = *s++ == '-';
			if (*s < '0' || *s > '9')
				goto out;
			while (*s >= '0' && *s <= '9')
				v = v * 10 + (*s++ - '0');
			if (lng)
				*va_arg(ap, unsigned long *) = neg ? 0 - v : v;
			else
				*va_arg(ap, unsigned *) = neg ? 0 - v : v;
			break;
		case 'c':
			if (!*s)
				goto out;
			*va_arg(ap, char *) = *s++;
			break;
		case 's':
			while (blank(*s))
				s++;
			if (!*s)
				goto out;
			width = width ? width : -1;	/* none given: the whole word */
			for (out = va_arg(ap, char *); *s && !blank(*s) && width; width--)
				*out++ = *s++;
			*out = 0;
			break;
		case '[':		/* "[^x]" only */
			stop = f[1];
			f += 3;
			if (!*s || *s == stop)
				goto out;
			width = width ? width : -1;
			for (out = va_arg(ap, char *); *s && *s != stop && width; width--)
				*out++ = *s++;
			*out = 0;
			break;
		default:
			goto out;
		}
		n++;
	}
out:
	va_end(ap);
	return n;
}

int app_fprintf(FILE *f, const char *fmt, ...)
{
	char line[768];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n >= (int)sizeof(line)) {		/* a long line is written whole, not cut before its new line */
		char *p = malloc(n + 1);

		if (!p)
			return -1;
		va_start(ap, fmt);
		vsnprintf(p, n + 1, fmt, ap);
		va_end(ap);
		fputs(p, f);
		free(p);
		return n;
	}
	fputs(line, f);
	return n;
}
