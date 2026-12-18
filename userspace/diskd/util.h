/* util.h - what diskd uses instead of stdio, printf, strtoull and strerror (the size of the binary, see README).
 * Integer only: no float, and no 64-bit division (libgcc), so nothing here pulls in the library's numeric code.
 */
#ifndef DISKD_UTIL_H
#define DISKD_UTIL_H

#include <stdarg.h>
#include <stddef.h>

/* the formatter: %s %c %d %u %llu %%; output cut to n (NUL-terminated when n > 0); returns the full length */
int vfmt(char *b, size_t n, const char *f, va_list ap);
int fmt(char *b, size_t n, const char *f, ...);
void say(const char *f, ...);			/* stderr: the text and a newline */

/* strerror() of the errnos diskd meets; "errno N" for the others (one static buffer: not reentrant) */
const char *errstr(int e);

int dec_u64(const char *s, unsigned long long *v);	/* digits only (at least one): 1 and *v; else 0 */

/* fn(line, arg) for each line of a file, without its '\n'; fn may change the line.  A line longer than the buffer
 * is skipped.  Returns 1 when fn asked to stop, else 0 (a file that cannot be opened: 0). */
int each_line(const char *path, int (*fn)(char *line, void *arg), void *arg);

/* fn(name, arg) for each entry of a directory except . and ..; fn returns 1 to stop.  Returns 1 when stopped,
 * 0 when all were seen, -1 when the directory cannot be opened.  No opendir(): no malloc in diskd. */
int each_dirent(const char *path, int (*fn)(const char *name, void *arg), void *arg);

#endif
