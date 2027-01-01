/* dmx.c: demux0 PES filters: the video PID to the decoder, the audio PID as a tap (tsplay.c). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/dvb/dmx.h>
#include <poll.h>
#include "dmx.h"
#include "state.h"

int dmx_live, dmx_adapter;

void dvb_path(char *buf, size_t n, const char *node)
{
	snprintf(buf, n, "/dev/dvb/adapter%d/%s", dmx_adapter, node);
}

int pes_filter(uint16_t pid, int decoder)
{
	struct dmx_pes_filter_params f;
	char dev[40];
	int fd;

	dvb_path(dev, sizeof(dev), "demux0");
	fd = open(dev, decoder ? O_RDWR : O_RDWR | O_NONBLOCK);

	if (fd < 0) {
		perror("demux0");
		return -1;
	}
	if (!decoder && ioctl(fd, DMX_SET_BUFFER_SIZE, 256 << 10) < 0)
		fprintf(stderr, "tsplay: PID 0x%04x: DMX_SET_BUFFER_SIZE: %s (the default buffer stays)\n", pid,
			strerror(errno));
	memset(&f, 0, sizeof(f));
	f.pid = pid;
	f.input = dmx_live ? DMX_IN_FRONTEND : DMX_IN_DVR;
	f.output = decoder ? DMX_OUT_DECODER : DMX_OUT_TAP;
	f.pes_type = decoder ? DMX_PES_VIDEO0 : DMX_PES_OTHER;
	f.flags = DMX_IMMEDIATE_START;
	if (ioctl(fd, DMX_SET_PES_FILTER, &f) < 0) {
		fprintf(stderr, "tsplay: PES filter on PID 0x%04x (%s): %s\n", pid, decoder ? "decoder" : "tap",
			strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

int sct_read(uint16_t pid, uint8_t tid, uint8_t *buf, size_t size, int ms)
{
	struct dmx_sct_filter_params f;
	struct pollfd p;
	char dev[40];
	int fd, n = -1;

	dvb_path(dev, sizeof(dev), "demux0");
	fd = open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0) {
		perror("demux0");
		return -1;
	}
	memset(&f, 0, sizeof(f));
	f.pid = pid;
	f.filter.filter[0] = tid;
	f.filter.mask[0] = 0xff;
	f.timeout = 0;
	f.flags = DMX_IMMEDIATE_START | DMX_CHECK_CRC | DMX_ONESHOT;
	if (ioctl(fd, DMX_SET_FILTER, &f) == 0) {
		p.fd = fd;
		p.events = POLLIN;
		for (; ms > 0 && !stop_req; ms -= 50)	/* in pieces: a stop does not wait for a table that is not coming */
			if (poll(&p, 1, ms < 50 ? ms : 50) == 1) {
				n = (int)read(fd, buf, size);
				break;
			}
	} else {
		fprintf(stderr, "tsplay: section filter on PID 0x%04x: %s\n", pid, strerror(errno));
	}
	close(fd);
	return n >= 3 ? n : -1;
}
