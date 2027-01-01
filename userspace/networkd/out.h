/* out: formatted output without stdio (no FILE, no malloc, no floating point, 32-bit arithmetic only) */
#ifndef OUT_H
#define OUT_H

#include <stdarg.h>
#include <stddef.h>

/*
 * Formats: those of aliplay/daemon/pfmt.c.
 * fmt_vsn/fmt_sn: like vsnprintf/snprintf (always terminated; returns the length written).
 */
int fmt_vsn(char *dst, size_t n, const char *fmt, va_list ap);
int fmt_sn(char *dst, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* one line (up to 255 bytes) with one write(): stdout / stderr */
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* buffered output to a file descriptor (status file, resolv.conf) */
struct out {
	int fd, err;
	unsigned int n;
	char buf[512];
};
void out_init(struct out *o, int fd);
void out_fmt(struct out *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int out_flush(struct out *o);		/* 0, or -1 when a write failed */

/* "123", "0x1F0000", "0755" (as strtol(s, NULL, 0)); -1 on anything else */
long parse_num(const char *s);

/* "..." of an SSID (or any bytes) for a reply: d needs 4 * strlen(s) + 3 */
void ctl_quote(char *d, const char *s);
#endif
