/* pfmt.h: force-included (-include) in every object of aliplayerd.  printf, fprintf, snprintf and vsnprintf become the
 * integer-only formatter of pfmt.c: the library's printf pulls in the soft-float code (about 20 kB on this CPU) for
 * nothing the player prints.  stdout and stderr are unbuffered in the daemon, so a write(2) per call is the same. */
#ifndef ALIPLAY_DAEMON_PFMT_H
#define ALIPLAY_DAEMON_PFMT_H

#include <stdarg.h>
#include <stdio.h>

int pf_vsnprintf(char *b, size_t n, const char *f, va_list ap);
int pf_snprintf(char *b, size_t n, const char *f, ...) __attribute__((format(printf, 3, 4)));
int pf_printf(const char *f, ...) __attribute__((format(printf, 1, 2)));
int pf_fprintf(FILE *fp, const char *f, ...) __attribute__((format(printf, 2, 3)));

#define printf(...)		pf_printf(__VA_ARGS__)
#define fprintf(fp, ...)	pf_fprintf(fp, __VA_ARGS__)
#define snprintf(...)		pf_snprintf(__VA_ARGS__)
#define vsnprintf(b, n, f, ap)	pf_vsnprintf(b, n, f, ap)

#endif
