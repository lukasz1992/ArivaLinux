/* info.h: what is known about the source being played (video format, audio format, the kernel resources it took),
   for the daemon's "event info ..." lines and its "info" command (daemon/proto.h).  The playback threads publish
   (info_video / info_audio / info_kernel), the daemon's poll loop takes the events (info_event) and answers "info"
   (info_get).  Every function is thread safe; nothing here blocks on a client. */
#ifndef ALIPLAY_CORE_INFO_H
#define ALIPLAY_CORE_INFO_H

#include <stddef.h>
#include <stdint.h>

enum { INFO_VIDEO, INFO_AUDIO, INFO_KERNEL, INFO_KINDS };
#define INFO_LINE 256			/* one line of text, "video codec=..." with its NUL */

/* unknown: 0 for the numbers, NULL for the strings, -1 for cp/tc/mc/range */
struct info_video {
	const char *codec;		/* "h264", "mpeg2", "mpeg1" */
	const char *profile, *level;	/* e.g. "high" / "4.0", "main" / "main" */
	unsigned int w, h;		/* displayed (H.264: after the cropping) */
	unsigned int coded_w, coded_h;	/* the decoded frame (whole macroblocks) */
	uint32_t fps_num, fps_den;	/* frames a second as a fraction; 0: not signalled */
	const char *fps_src;		/* "vui" (H.264 timing_info), "code" (MPEG frame_rate_code), "none" */
	const char *scan;		/* "progressive", "interlaced", "mbaff" */
	unsigned int dar_w, dar_h;	/* display aspect ratio as signalled (MPEG-2); 0: from the SAR (info.c) */
	unsigned int sar_w, sar_h;	/* sample aspect ratio (H.264 VUI) */
	int cp, tc, mc;			/* colour_primaries, transfer_characteristics, matrix_coefficients */
	int range;			/* 0 limited, 1 full */
	uint32_t kbps_max;		/* the declared maximum: H.264 HRD bit_rate, MPEG bit_rate_value */
};

struct info_audio {
	const char *codec;		/* "mp2", "ac3", "eac3", "aac" */
	const char *profile;		/* "layer2", "lc", "he", "hev2", NULL */
	unsigned int rate, ch, kbps;	/* kbps 0: not in the header (AAC) */
	char lang[4];			/* ISO 639-2 from the PMT, "" unknown */
};

struct info_kernel {
	uint32_t frames, frame_bytes;	/* ALI_VE_IOCALLOC frame slots, the bytes of one frame (ALI_VE_IOCPOOL) */
	uint32_t vbv_bytes;		/* the whole VBV region (ring + its AU / SC records, ALI_VE_IOCPOOL) */
	uint32_t vbv_ring_bytes;	/* of which the stream ring (ALI_VE_IOCRING) */
	uint32_t ts_ring_bytes;		/* the demux's TS ring (dvr0 -> TSG -> DMX0) */
	uint32_t au_records, sc_records;	/* ALI_VE_IOCRING */
	uint32_t pool_bytes;		/* see info_kernel() */
};

/* the daemon: a byte goes to fd (a non-blocking pipe) whenever an event is waiting; -1: none */
void info_set_wake(int fd);
/* publish what a playback thread found; an event is queued only when the line differs from the last one */
void info_video(const struct info_video *v);
void info_audio(const struct info_audio *a);
void info_kernel(const struct info_kernel *k);
/* the source ended: nothing is known any more (events still queued are delivered) */
void info_clear(void);
/* a new source: nothing known, nothing queued */
void info_reset(void);
/* the next queued event, e.g. "video codec=h264 ...": 1 and out[n], 0 none queued */
int info_event(char *out, size_t n);
/* the current line of kind INFO_*: 1 and out[n], 0 unknown */
int info_get(int kind, char *out, size_t n);
/* the ISO 639 language of PID pid (ISO_639_language_descriptor) in the PMT section sec[len]; out stays as it is when
   there is none */
void info_pmt_lang(const uint8_t *sec, unsigned int len, uint16_t pid, char out[4]);

#endif
