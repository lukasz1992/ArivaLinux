#ifndef COMMON_FMT_H
#define COMMON_FMT_H
#include <stdarg.h>
#include <stddef.h>

int vfmt(char *b, size_t n, const char *f, va_list ap);
int fmt(char *b, size_t n, const char *f, ...);
void say(const char *f, ...);			/* stderr: the text and a newline */

#endif
