/* fmt.h: force-included (-include) in every object of the application.  The library's printf and scanf bring the
 * soft-float code with them (some 45 kB on this CPU); nothing here prints or reads a fraction.  snprintf & co. are
 * aliplayerd's formatter (pfmt.c), sscanf is the small one in fmt.c. */
#ifndef APP_FMT_H
#define APP_FMT_H

#include "../../aliplay/daemon/pfmt.h"

/* %u %d %ld %c %Ns %N[^x], literal characters and blanks; returns the number of fields stored */
int app_sscanf(const char *s, const char *fmt, ...) __attribute__((format(scanf, 2, 3)));
/* the others of the family have no replacement here: not to be used */
#include <stdio.h>
#pragma GCC poison fscanf scanf vfscanf vscanf
/* unlike pfmt's, this one goes through the stream's buffer (files written with fputs as well) */
int app_fprintf(FILE *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#define sscanf(...)	app_sscanf(__VA_ARGS__)
#undef fprintf
#define fprintf(...)	app_fprintf(__VA_ARGS__)

#endif
