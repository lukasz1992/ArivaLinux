#ifndef COMMON_MOUNTS_H
#define COMMON_MOUNTS_H
#include <stddef.h>

size_t mounts_read(char *buf, size_t size);	/* /proc/mounts as text; its length, 0 if it cannot be read */
int mounts_field(const char *l, int k, char *out, size_t size);	/* field k of the line at l; 0: missing, too long */

#endif
