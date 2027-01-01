/* map.h: channelId -> service (onid, tsid, sid), built from the carousel's channels.sqlite; the pictures are
 * named by channelId, the files by tsid_sid. */
#ifndef MAP_H
#define MAP_H
#include <stdint.h>
#include "mem.h"
#define MAP_MAX 640
struct chan {
	uint32_t id;
	uint16_t onid, tsid, sid;
	uint8_t seen;		/* a picture of this channel came in this run */
	uint8_t done;		/* its service's file is written or already current in this run */
	uint8_t state;		/* the file on disk: 0 none, 1 80x60 only, 2 both sizes */
	uint8_t nopic;		/* no picture in the last complete round (nopic.bin) */
};
#define map_tab ((struct chan *)(lf_block[1] + B_MAP))
extern int map_n;
extern int map_ready;		/* 1 once a whole database was read; pictures are used only then */
void map_clear(void);
/* 0 = added, 1 = already there (the first one stays) or not wanted, -1 = full or bad values */
int map_add(uint32_t id, uint32_t onid, uint32_t tsid, uint32_t sid);
/* which services to keep: 0 leaves one out, as if it had not been sent.  NULL: all.  Stays over map_clear() */
extern int (*map_wants)(unsigned int tsid, unsigned int sid);
int map_find(uint32_t id);	/* index or -1 */
#endif
