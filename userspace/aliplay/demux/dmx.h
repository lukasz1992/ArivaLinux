#ifndef ALIPLAY_DEMUX_DMX_H
#define ALIPLAY_DEMUX_DMX_H

#include <stdint.h>

extern int dmx_adapter;	/* N of /dev/dvb/adapterN (the tuner), 0 unless "live N" */
void dvb_path(char *buf, size_t n, const char *node);	/* "/dev/dvb/adapterN/NODE" */
extern int dmx_live;		/* the filters take the tuner's stream (DMX_IN_FRONTEND), not dvr0's */

int pes_filter(uint16_t pid, int decoder);
/* one PSI section of table tid on pid into buf (from its table id); its length, or -1 (none within ms) */
int sct_read(uint16_t pid, uint8_t tid, uint8_t *buf, size_t size, int ms);

#endif
