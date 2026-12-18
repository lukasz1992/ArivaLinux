/* alsa.c: the ALSA PCM sink of tsplay, through the kernel's ioctls (no alsa-lib). Moved from tsplay.c. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <time.h>
#include <sound/asound.h>
#include "alsa.h"

void set_mask(struct snd_pcm_hw_params *p, int n, unsigned int v)
{
	struct snd_mask *m = &p->masks[n - SNDRV_PCM_HW_PARAM_FIRST_MASK];

	memset(m, 0, sizeof(*m));
	m->bits[v >> 5] |= 1u << (v & 31);
}

void set_int(struct snd_pcm_hw_params *p, int n, unsigned int v)
{
	struct snd_interval *i = &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	i->min = i->max = v;
	i->openmin = i->openmax = 0;
	i->integer = 1;
}

int pcm_open(int dev, unsigned int period)
{
	struct snd_pcm_hw_params hw;
	struct snd_pcm_sw_params sw;
	char path[40];
	unsigned int bsize;
	int fd;

	snprintf(path, sizeof(path), "/dev/snd/pcmC0D%dp", dev);
	/* O_NONBLOCK: a device another program holds says EBUSY at once (a blocking open waits until it is let go, and
	   the whole player with it); the writes are blocking again from here */
	fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		perror(path);
		return -1;
	}
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
	memset(&hw, 0, sizeof(hw));
	for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK; i++)
		memset(&hw.masks[i], 0xff, sizeof(hw.masks[i]));
	for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i++)
		hw.intervals[i].max = ~0u;
	hw.rmask = ~0u;
	hw.info = ~0u;
	set_mask(&hw, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	set_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	set_mask(&hw, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
	set_int(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	set_int(&hw, SNDRV_PCM_HW_PARAM_RATE, 48000);
	set_int(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period);
	set_int(&hw, SNDRV_PCM_HW_PARAM_PERIODS, 4);
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0) {
		perror("tsplay: HW_PARAMS");
		close(fd);
		return -1;
	}
	bsize = hw.intervals[SNDRV_PCM_HW_PARAM_BUFFER_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min;
	if (!bsize || bsize > 0x3fffffffu) {	/* (the boundary below doubles it) */
		fprintf(stderr, "tsplay: HW_PARAMS: buffer size %u\n", bsize);
		close(fd);
		return -1;
	}
	memset(&sw, 0, sizeof(sw));
	sw.avail_min = period;
	/* start with 3 periods queued: the driver keeps 3 periods in the engine's ring (FILL_AHEAD), fewer at the start
	 * would go out as silence */
	sw.start_threshold = 3 * period;
	sw.stop_threshold = bsize;
	sw.boundary = bsize;
	while (sw.boundary * 2 <= 0x7fffffffu - bsize)
		sw.boundary *= 2;
	if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0 || ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
		perror("tsplay: SW_PARAMS/PREPARE");
		close(fd);
		return -1;
	}
	printf("tsplay: audio on %s, 48 kHz, period %u x 4\n", path, period);
	return fd;
}

#define XRUN_TRIES 8		/* underruns in a row (PREPARE, write again) before the frames are given up */

void pcm_write(int fd, const int16_t *lr, unsigned int frames)
{
	unsigned int xruns = 0;

	while (frames) {
		struct snd_xferi x = { 0, (void *)lr, frames };

		if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0) {
			if (errno == EINTR)
				continue;	/* (nothing was written: the same frames again) */
			if (errno == EPIPE && xruns++ < XRUN_TRIES) {
				if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
					perror("tsplay: PREPARE");
					return;
				}
				continue;
			}
			perror("tsplay: WRITEI");
			return;
		}
		/* a signal can end the write after part of it: the rest goes on from there */
		if (x.result <= 0 || (snd_pcm_uframes_t)x.result > frames)
			return;
		lr += 2 * (size_t)x.result;
		frames -= (unsigned int)x.result;
	}
}

int64_t pcm_delay(int fd)
{
	snd_pcm_sframes_t d = 0;

	if (ioctl(fd, SNDRV_PCM_IOCTL_DELAY, &d) < 0 || d < 0)
		return 0;
	return (int64_t)d * 90000 / 48000;
}

/* mixer controls through /dev/snd/controlC0 (no alsa-lib): ali-snd has "PCM Playback Switch" (0 = muted, the
   HDMI transmitter then sends zeros) and "PCM Playback Volume" 0..100 */
static int mixer_io(const char *name, long *v, int write)
{
	struct snd_ctl_elem_value e;
	int fd = open("/dev/snd/controlC0", O_RDWR | O_CLOEXEC), r;

	if (fd < 0)
		return -1;
	memset(&e, 0, sizeof(e));
	e.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	snprintf((char *)e.id.name, sizeof(e.id.name), "%s", name);
	if (write)
		e.value.integer.value[0] = e.value.integer.value[1] = *v;
	r = ioctl(fd, write ? SNDRV_CTL_IOCTL_ELEM_WRITE : SNDRV_CTL_IOCTL_ELEM_READ, &e);
	close(fd);
	if (r < 0)
		return -1;
	*v = e.value.integer.value[0];
	return 0;
}

int mixer_get(const char *name, long *v)
{
	return mixer_io(name, v, 0);
}

int mixer_set(const char *name, long v)
{
	return mixer_io(name, &v, 1);
}
