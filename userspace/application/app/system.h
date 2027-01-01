/* system.h: the configuration to a USB disk and back, factory settings, the update from a disk */
#ifndef APPLICATION_SYSTEM_H
#define APPLICATION_SYSTEM_H

#include <stddef.h>

/* the first disk mounted: its directory.  NULL, or the language key of what is wrong */
const char *system_disk(char *mount, size_t n);
int system_backup(const char *mount);		/* to <mount>/ariva-backup: files copied, -1: failed */
int system_restore(const char *mount);		/* from there: files copied, -1: failed */
int system_telnet(void);
int system_set_telnet(int on);
void system_forget(int network);		/* factory settings; network: the Wi-Fi and addresses too */
#define SYSTEM_IMAGES 32
struct system_image { char name[96]; unsigned int kib; };
int system_images(const char *mount);		/* the *.abs files in the root of the disk, at most SYSTEM_IMAGES */
const struct system_image *system_image(int i);
/* aliupdate accepts the file (nothing is written): NULL, or its words */
const char *system_update_check(const char *mount, int i);
const char *system_update_run(const char *mount, int i);	/* writes and restarts; returns only when it failed */

#endif
