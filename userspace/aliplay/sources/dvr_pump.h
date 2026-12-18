#ifndef ALIPLAY_SOURCES_DVR_PUMP_H
#define ALIPLAY_SOURCES_DVR_PUMP_H

#include <stdint.h>
#include "tsrc.h"

/* the feeder's state (the TS file and the dvr0 device, the video PID and what goes to the TSG) */
struct feeder {
	struct tsrc *src;		/* the file as TS packets (tsrc.h); NULL: the tuner (no feeder) */
	int dvr;
	uint16_t vpid;			/* 0: no video (sound only: no VBV ring to wait for, no end of stream to mark) */
	int h264;
	uint8_t keep[8192 / 8];		/* PIDs that go to the TSG */
};
void *feeder_main(void *arg);

#endif
