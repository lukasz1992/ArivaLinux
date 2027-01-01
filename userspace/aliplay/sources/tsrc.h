/* tsrc.h: a packet source.  Whatever the file is (TS with 188 / 192 / 204 byte packets, MP4 / MOV, MPEG program
   stream, MP3, WAV), the feeder gets plain 188-byte TS packets from it: a container is remuxed on the fly
   (tsmux.h).  Everything behind the source (dvr0, the demux, the decoders) only knows TS.

   A remuxing source always uses the same PIDs (tsmux.h) and a PAT + PMT at the start of its output, again after every
   seek and about every 500 ms of media time; the stream types it puts in the PMT:
       video   0x1b H.264, 0x02 MPEG-2, 0x01 MPEG-1
       audio   0x0f AAC (ADTS), 0x81 AC-3, 0x87 E-AC-3, 0x03 MPEG audio (layer I, II, III),
               0x80 PCM (audio.c: "APCM" frames, see tsrc_pcm below)
   Time: the PTS of media time t (ms from the start of the file) is  src->origin + t * 90.  PCR packets (PCR PID) are
   sent ahead of the data they belong to:  PCR = DTS - 45000 (the decoder's buffer delay, 0.5 s), at least every
   100 ms of media time and never decreasing, so that the feeder's pacing (dvr_pump.c) plays the file in real time.
   origin is at least 90000 (so that DTS - 45000 stays positive).

   No big allocations while playing (no-MMU: a block must be contiguous, memory is fragmented): a buffer is at most
   64 KiB, a frame bigger than that goes out in pieces (tspes_put).  The code runs on the feeder thread (16 KiB
   stack): no big arrays on the stack. */
#ifndef ALIPLAY_SOURCES_TSRC_H
#define ALIPLAY_SOURCES_TSRC_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct tsrc;

struct tsrc_ops {
	/* the next packets into buf: whole 188-byte packets, at most max (max >= 4096) bytes.  Returns the bytes (> 0),
	   0 at the end of the file, -1 on a read error (errno set) */
	ssize_t (*read)(struct tsrc *s, uint8_t *buf, size_t max);
	/* continue at media time ms (0 .. duration): the next read starts at a point the decoders can start from (a
	   key frame, a sound frame) at or just before ms (TS: the first one after).  Returns the media time reached (ms), or
	   -1 (not possible: the source stays where it was).  Also used with 0 to start again from the beginning */
	int64_t (*seek)(struct tsrc *s, int64_t ms);
	void (*close)(struct tsrc *s);		/* frees the source and closes the file */
	/* OPTIONAL (NULL for the remuxers, which know everything at open): the player has found the programme in the PAT / PMT
	   of the first packets: the PCR PID and the video / audio PIDs (0: none).  The TS source measures duration_ms and
	   origin now.  Called once, before the first seek */
	void (*programme)(struct tsrc *s, uint16_t pcr_pid, uint16_t vpid, uint16_t apid);
	/* OPTIONAL: called now and then from ANOTHER thread (status): refresh duration_ms when the file has grown (a recording
	   in progress).  Must only use pread() on fd, never touch the read position */
	void (*update)(struct tsrc *s);
};

struct tsrc {
	const struct tsrc_ops *ops;
	int fd;				/* the file (owned by the source) */
	int64_t duration_ms;		/* -1: not known */
	uint64_t origin;		/* the 90 kHz timestamp of media time 0; position = (pts - origin) / 90 ms */
	const char *name;		/* "ts", "mp4", "fmp4", "ps", "mp3", "wav" (messages) */
	int net;			/* 1: its bytes come through the network and may be late */
	int noseek;			/* 1: nowhere but the start, even for a file */
};

/* The constructors: fd is a regular file at any position.  They return the source (fd is theirs from then on), or NULL:
   with tsrc_err == NULL "not this format" (fd is untouched, the caller tries the next one), otherwise tsrc_err names
   what is wrong with a file that is this format ("fragmented MP4 is not supported", "HEVC video"): the caller gives up. */
extern const char *tsrc_err;
struct tsrc *tsrc_ts_open(int fd);	/* tsrc_ts.c: TS with 188, 192 (M2TS) or 204 byte packets */
struct tsrc *tsrc_mp4_open(int fd);	/* mp4.c: MP4 / MOV */
struct tsrc *tsrc_ps_open(int fd);	/* ps.c: MPEG-1 / MPEG-2 program stream (.mpg, VOB) */
struct tsrc *tsrc_mp3_open(int fd);	/* mp3_src.c */
/* stream.c: a pipe or socket with TS, MPEG audio or AAC (ADTS), read once.  fd is the source's when it is returned */
struct tsrc *tsrc_stream_open(int fd);
/* mp4.c: fragmented MP4 from one pipe (one track) or two (fd2 >= 0: the other track); pre: the bytes already read from
   fd.  The descriptors are the source's when it is returned */
/* a fragmented MP4 source can also give its access units without the TS around them (-1: this source cannot).  next:
   1 and *u, 0 at the end; then read writes the unit (H.264 as Annex B with the parameter sets, or ADTS frames; at most
   u->max bytes) and returns its length, -1 on an error.  Not to be mixed with ops->read once it has started */
struct tsrc_es {
	int video;
	uint64_t pts;			/* 90 kHz */
	size_t max;
	int64_t ahead;			/* sound: how long before the next picture's decode time it is, 90 kHz (0: no picture) */
};
int tsrc_es_next(struct tsrc *s, struct tsrc_es *u);
ssize_t tsrc_es_read(struct tsrc *s, uint8_t *out);
struct tsrc *tsrc_fmp4_open(int fd, int fd2, const uint8_t *pre, size_t pre_len);
struct tsrc *tsrc_wav_open(int fd);	/* wav.c */

/* tries them all (the order matters: the cheap signatures first).  NULL: tsrc_err or "unknown format" */
struct tsrc *tsrc_open(int fd);

/* PCM (stream type 0x80) for audio.c: PES payload = frames of  "APCM" rate[3] (little endian, Hz) 0x00 then 1024
   stereo s16le sample pairs (the last frame padded with zeros); rate <= 48000 */
#define TSRC_PCM_HDR 8
#define TSRC_PCM_SAMPLES 1024

#endif
