/* disk.h: the disk for recordings, asked from diskd (userspace/diskd/proto.h) */
#ifndef APPLICATION_DISK_H
#define APPLICATION_DISK_H

#include <stddef.h>

/* the directory of recordings on the first disk mounted; write: make it writable and create it.
 * NULL, or the language key of what is wrong */
const char *disk_recordings(char *dir, size_t n, int write);

struct disk_info {
	char dev[16], label[40], fs[8], mount[128];	/* mount "": not mounted */
	long long size;
};

void disk_prepare(void);				/* call often: makes the disk writable ahead, never waits */
/* is this the disk of that name, "LABEL", "LABEL (sda1)" or "sda1"?  0: no, 1: by its label only, 2: yes */
int disk_matches(const char *name, const char *label, const char *dev);
void disk_prefer(const char *name);			/* label (or device) of the disk for recordings; "": any */
int disk_list(struct disk_info *d, int max);
int disk_eject(const char *dev);			/* 1: unmounted */
int disk_writable(const char *mount);			/* 1: now read-write */

#endif
