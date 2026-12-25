/* tsrc.c: the format detection: the first constructor that knows the file wins (tsrc.h) */
#include <fcntl.h>
#include <unistd.h>
#include "tsrc.h"

const char *tsrc_err;

struct tsrc *tsrc_open(int fd)
{
	static struct tsrc *(*const open_fn[])(int) = {
		tsrc_ts_open, tsrc_wav_open, tsrc_mp4_open, tsrc_ps_open, tsrc_mp3_open,
	};

	tsrc_err = NULL;
	for (unsigned int i = 0; i < sizeof(open_fn) / sizeof(open_fn[0]); i++) {
		struct tsrc *s;

		lseek(fd, 0, SEEK_SET);
		s = open_fn[i](fd);
		if (s) {
			posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);	/* the format probe read: those pages are not needed again */
			return s;
		}
		if (tsrc_err)
			return NULL;
	}
	tsrc_err = "unknown file format";
	return NULL;
}
