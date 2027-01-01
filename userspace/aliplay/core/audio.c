/* audio.c: the audio thread of tsplay: PES in (pes.c), frames decoded (decoders/), PCM out (sinks/audio),
   and the audio master clock (aclock.c).  Moved from tsplay.c; the PES loop is pes_scan(). */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <time.h>
#include <sound/asound.h>
#include "pages.h"
#include "state.h"
#include "mp2.h"
#include "mp3.h"
#include "tsrc.h"
#include "ac3.h"
#include "aac.h"
#include "disp.h"
#include "alsa.h"
#include "aclock.h"
#include "pes.h"
#include "pace.h"
#include "ring.h"
#include "audio.h"
#include "info.h"

/* res: RES_FRAMES stereo frames.  A piece of `max_in` input frames gives at most max_in * 48000 / rate + 2 frames:
   1152 at 16 kHz is 3458, lower rates (AAC 7.35 .. 11.025 kHz) take proportionally smaller pieces */
#define RES_FRAMES 3460

/* pc: a live stream, kept at the broadcaster's pace (pace.h); NULL: as it is */
static void pcm_out(int pcm, int16_t *in, unsigned int n, unsigned int rate, int16_t *res, struct pace *pc)
{
	unsigned int max_in = rate >= 16000 ? 1152 : rate * 1152 / 16000;

	if (rate == 48000) {
		pcm_write(pcm, in, pc ? pace_cut(pc, in, n) : n);
		return;
	}
	if (!max_in || rate > 48000)
		return;
	for (unsigned int at = 0; at < n;) {
		unsigned int part = n - at > max_in ? max_in : n - at;
		int k = mp2_resample(in + 2 * at, (int)part, rate, res, RES_FRAMES);

		pcm_write(pcm, res, pc && k > 0 ? pace_cut(pc, res, (unsigned int)k) : (unsigned int)k);
		at += part;
	}
}

/* "event info audio" for a frame about to be played; published only when what it says changes (*last: what was) */
static void audio_info(struct info_audio *last, const char *lang, const char *codec, const char *profile,
		       unsigned int rate, unsigned int ch, unsigned int kbps)
{
	if (last->codec == codec && last->profile == profile && last->rate == rate && last->ch == ch &&
	    last->kbps == kbps)
		return;
	*last = (struct info_audio){ .codec = codec, .profile = profile, .rate = rate, .ch = ch, .kbps = kbps };
	snprintf(last->lang, sizeof(last->lang), "%s", lang);
	info_audio(last);
}

/* a DTS core frame (ETSI TS 102 114: sync 7FFE8001, big endian 16-bit words): its length in bytes, the samples it
   holds (512, 1024 or 2048) and the bit rate code, or 0 when this is not one we pass through (48 kHz only) */
static unsigned int dts_header(const uint8_t *p, size_t n, unsigned int *samples, unsigned int *kbps)
{
	static const uint16_t rate_kbps[25] = { 32, 56, 64, 96, 112, 128, 192, 224, 256, 320, 384, 448, 512, 576, 640,
						768, 960, 1024, 1152, 1280, 1344, 1408, 1411, 1472, 1536 };
	uint32_t v;
	unsigned int blocks, bytes, rate;

	if (n < 10 || p[0] != 0x7F || p[1] != 0xFE || p[2] != 0x80 || p[3] != 0x01)
		return 0;
	v = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
	if (!(v >> 31))				/* a termination frame */
		return 0;
	blocks = ((v >> 18) & 127) + 1;		/* 32 samples each */
	bytes = ((v >> 4) & 0x3FFF) + 1;
	if ((blocks != 16 && blocks != 32 && blocks != 64) || bytes < 96 || bytes + 8 > blocks * 32 * 4)
		return 0;			/* only the sizes of IEC 61937 types 11, 12 and 13 */
	if (((p[8] >> 2) & 15) != 13)		/* SFREQ 13: 48 kHz, what the bypass device runs at */
		return 0;
	rate = ((p[8] & 3) << 3) | (p[9] >> 5);
	*samples = blocks * 32;
	*kbps = rate < 25 ? rate_kbps[rate] : 0;
	return bytes;
}

/* paused (play_pause): the video clock is held where the speaker is, and the card keeps running on silence written
   here, a period whenever less than two are queued: stopping it (DRAIN, PREPARE) sets the HDMI transmitter's audio
   up again, which blanks some TVs.  The sound queued before the pause plays out (~0.1 s).  On resume the clock
   restarts from the sound once it is buffered (state 2: aclock_after); on a stop while paused it runs again. */
static void audio_pause(int pcm, struct aclock *c, unsigned int period)
{
	int hold = c->sync && disp_audio_master && c->have_end;
	int64_t two = (int64_t)2 * period * 90000 / 48000;

	if (hold)
		disp_set_clock((int64_t)((c->end_pts - (uint64_t)pcm_delay(pcm)) & 0x1FFFFFFFFULL), 1);
	while (pause_req && !stop_req && !video_done) {
		if (pcm_delay(pcm) < two)
			pcm_write(pcm, c->zero, period);
		else
			usleep(10000);
	}
	if (!hold)
		return;
	if (stop_req || video_done)
		disp_set_clock(disp_clock(), 0);
	else
		c->state = 2;
}

/* A stream from the network comes in bursts, with breaks far longer than what the card holds.  Without a reserve the
   video clock stops at every one of them, and a moment later again.  So the sound waits (and with it the clock, held at
   the first picture or where the sound ran dry) until a->reserve ms of it are there.  What a break adds to the delay
   stays, so the next one of that length is not noticed. */
struct reserve {
	int wait;			/* filling up */
	unsigned long holds, told;	/* aclock's count when last looked at, and when last told */
	uint64_t since, told_at;	/* ms */
};

static uint64_t mono_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/* 1: not enough yet */
static int reserve_wait(struct reserve *w, const struct audio *a, struct aclock *c, const uint8_t *in, size_t in_len, size_t in_sz)
{
	uint64_t now = mono_ms(), last, first;
	int64_t clk = c->sync ? disp_clock() : -1;

	if (!w->wait) {
		if (c->holds == w->holds)
			return 0;
		w->wait = 1;
		w->since = now;
	}
	w->holds = c->holds;
	if (now - w->since < 5000 && in_len < in_sz - 8192 &&	/* (no picture for long, or no time stamps: as it comes) */
	    !(es_ring && clk >= 0 && ring_free() < ring_size() / 4)) {
		if (c->sync ? clk < 0 : !pes_first(in, in_len, &first))
			return 1;
		if (!pes_newest(in, in_len, &last) ||
		    pts_diff(last, c->sync ? (uint64_t)clk : first) < (int64_t)a->reserve * 90)
			return 1;
	}
	w->wait = 0;
	if (w->holds > w->told && (!w->told || now - w->told_at > 10000)) {
		printf("tsplay: live: the stream ran dry (%lu times by now), the picture stood for %u ms\n", w->holds,
		       (unsigned int)(now - w->since));
		w->told = w->holds;
		w->told_at = now;
	}
	return 0;
}

void *audio_main(void *arg)
{
	struct audio *a = arg;
	/* es_buf: a whole PES (E-AC-3 at 1.4 Mbit/s with 6 frames a PES: about 24 KB) */
	enum { IN_SZ = 65536, ES_SZ = 32768, PCM_IN_SZ = sizeof(int16_t) * 2 * AAC_MAX_SAMPLES, BURST_SZ = 8192 };
	uint8_t *in = pages_alloc(IN_SZ), *es_buf = pages_alloc(ES_SZ);
	/* a frame: 384 / 1152 (MPEG audio), 256..1536 (AC-3 / E-AC-3), 1024 / 2048 a raw block (AAC) stereo frames;
	   resampled to 48 kHz in pieces that fit res (pcm_out) */
	int16_t *pcm_in = pages_alloc(PCM_IN_SZ), *res = malloc(sizeof(int16_t) * 2 * RES_FRAMES);
	uint8_t *burst = pages_alloc(BURST_SZ);		/* the longest burst: a DTS frame of 2048 samples */
	size_t in_len = 0, es_n = 0, pts_at = (size_t)-1;
	uint64_t pts = 0, next_pts = 0;
	/* ac3: AC-3 or E-AC-3 (one decoder); the bypass takes AC-3 only (an E-AC-3 burst is Pc 21, 4x longer) */
	int have_next = 0, pcm, ac3 = a->type == 0x81 || a->type == 0x87, dts = a->type == 0x82;
	int bypass = audio_raw && (a->type == 0x81 || dts);	/* DTS has no decoder here: it is only passed through */
	/* aac: ADTS (0x0f) or LATM (0x11); the framing really used is taken from the first sync word found */
	int aac = a->type == 0x0f || a->type == 0x11, latm = -1;
	int pcmfmt = a->type == 0x80;		/* "APCM" frames of a WAV file (sources/tsrc.h) */
	unsigned long frames = 0, bad_pes = 0;
	struct info_audio said = { 0 };		/* the last "event info audio" */
	struct aclock ck = { .sync = a->sync, .start_ticks = (int64_t)3 * (bypass ? 1536 : 1024) * 90000 / 48000 };
	struct reserve rsv = { .wait = 1, .since = mono_ms() };
	struct pace pace = { 0 }, *live = a->live ? &pace : NULL;
	uint64_t newest = 0, jump_to = 0, told = 0;
	int have_newest = 0, jumping = 0;
	unsigned long held = 0;
	ck.zero = calloc(2 * 1536, sizeof(int16_t));	/* pcm_silence: 1024 frames a write; a paused bypass: one 1536 period */

	pcm = pcm_open(bypass ? 1 : 0, bypass ? 1536 : 1024);
	if (pcm < 0 || !in || !es_buf || !pcm_in || !res || !burst || !ck.zero) {
		if (pcm >= 0)
			close(pcm);
		pages_free(in, IN_SZ); pages_free(es_buf, ES_SZ); pages_free(pcm_in, PCM_IN_SZ); free(res); pages_free(burst, BURST_SZ); free(ck.zero);
		audio_gone = 1;		/* no sound: the video runs free (disp.c; the display may not be open yet) */
		if (a->sync)
			disp_set_clock(disp_clock() >= 0 ? disp_clock() : 0, 0);
		return NULL;
	}
	if (a->type == 0x03 || a->type == 0x04)
		mp3_reset();	/* layer III keeps a bit reservoir and the overlap of the last frame */
	if (aac)
		aac_reset();	/* the state block is new for this source; cfg & co. are statics of aac.c (MPEG audio:
				   mp2_attach(), AC-3: its state is all in the block) */
	for (;;) {
		if (pause_req && !stop_req && !video_done) {
			audio_pause(pcm, &ck, bypass ? 1536 : 1024);
			continue;
		}
		if (stop_req)
			break;			/* stopped (a live source never runs dry) */
		/* read only into free room: what is in in[] waits until es_buf[] has taken it */
		ssize_t r = in_len < IN_SZ ? read(a->dmx, in + in_len, IN_SZ - in_len) : 0;
		size_t at = 0;
		int es_full;

		if (r < 0 && errno == EOVERFLOW)
			fprintf(stderr, "tsplay: audio: demux buffer overflow\n");
		if (r < 0 && errno != EINTR && errno != EOVERFLOW && errno != EAGAIN)
			break;
		if (r > 0)
			in_len += (size_t)r;
		else if (!in_len) {
			if (video_done)
				break;
			aclock_idle(&ck, pcm);
			usleep(5000);
			continue;
		}
		if (live && r > 0 && pes_newest(in, in_len, &newest))
			have_newest = 1;
		if (live && r > 0 && have_newest && ck.have_end && ck.state == 1 && !jumping) {
			uint64_t now = mono_ms(), at_speaker = (ck.end_pts - (uint64_t)pcm_delay(pcm)) & 0x1FFFFFFFFULL;
			int64_t much;

			if (a->reserve && ck.holds != held)	/* a break of the network: what it added stays */
				pace_again(live, now);
			held = ck.holds;
			pace_look(live, pts_diff(newest, at_speaker), now, (int64_t)(a->reserve ? a->reserve + 300 : 1000) * 90);
			much = pace_jump(live, es_ring && ring_free() < ring_size() / 8, now);
			if (much) {
				jump_to = (ck.end_pts + (uint64_t)much) & 0x1FFFFFFFFULL;
				jumping = 1;
				printf("tsplay: live: %d ms too late (video buffer %u %% free): jumping over them\n", (int)(much / 90),
				       es_ring ? ring_free() / (ring_size() / 100) : 100);
			}
			if (!told)
				told = now;
			if (now - told > 600000) {
				told = now;
				printf("tsplay: live: %d ms behind, %d kept, %lu samples taken out\n", (int)(live->lag / 90),
				       (int)(live->base / 90), live->cut);
			}
		}
		if (a->reserve && reserve_wait(&rsv, a, &ck, in, in_len, IN_SZ)) {
			aclock_idle(&ck, pcm);
			usleep(10000);
			continue;
		}
		/* PES packets: pes.c */
		at = pes_scan(in, in_len, es_buf, &es_n, ES_SZ, &pts, &pts_at, &bad_pes, &es_full);
		memmove(in, in + at, in_len - at);
		in_len -= at;
		if (r <= 0 && !at) {		/* only a partial PES: wait for the rest */
			if (video_done)
				break;
			aclock_idle(&ck, pcm);
			usleep(5000);
		}

		/* frames */
		{
			size_t f = 0;

			while (f + 8 <= es_n) {
				size_t len;
				unsigned int ticks;
				uint64_t fpts;
				struct mp2_header hd;
				struct ac3_header ah;
				struct aac_header xh;
				struct mp3_header mh;
				unsigned int pcm_rate = 48000;
				int mp3f = 0;
				unsigned int dts_samples = 0, dts_kbps = 0;
				int aac_ret = 0;

				if (aac) {
					int at_latm = es_buf[f] == 0x56 && (es_buf[f + 1] & 0xE0) == 0xE0;	/* 0x2B7 */
					int at_adts = es_buf[f] == 0xFF && (es_buf[f + 1] & 0xF6) == 0xF0;

					if (!(latm != 0 && at_latm) && !(latm != 1 && at_adts)) {
						f++;
						continue;
					}
					if (!aac_sync(es_buf + f, es_n - f, at_latm, &xh)) {
						f++;
						continue;
					}
					len = xh.bytes;
					if (!len || len > 8192 + 3) { f++; continue; }
					if (f + len > es_n)
						break;
					latm = at_latm;
					/* decoded first: an HE-AAC frame says what it is (rate, length) only when decoded */
					aac_ret = aac_decode(es_buf + f, &xh, pcm_in);
					if (aac_ret == 1) {		/* LATM before its StreamMuxConfig: nothing yet */
						f += len;
						continue;
					}
					if (!xh.rate || xh.rate > 48000 || !xh.samples) {	/* (resampling only goes up to 48 kHz) */
						f += len;
						continue;
					}
					ticks = (unsigned int)((uint64_t)xh.samples * 90000 / xh.rate);
				} else if (dts) {
					len = dts_header(es_buf + f, es_n - f, &dts_samples, &dts_kbps);
					if (!len) {
						f++;
						continue;
					}
					ticks = dts_samples * 90000 / 48000;
				} else if (ac3) {
					if (es_buf[f] != 0x0B || es_buf[f + 1] != 0x77 || !ac3_header(es_buf + f, es_n - f, &ah) ||
					    (bypass && ah.rate != 48000)) {	/* the bypass device runs at 48 kHz */
						f++;
						continue;
					}
					len = ah.bytes;
					if (ah.eac3 && (ah.dependent || ah.substream)) {	/* extra channels / programmes: not played */
						if (f + len > es_n)
							break;
						f += len;
						continue;
					}
					ticks = (unsigned int)((uint64_t)ah.samples * 90000 / ah.rate);
				} else if (pcmfmt) {
					if (memcmp(es_buf + f, "APCM", 4)) {
						f++;
						continue;
					}
					pcm_rate = es_buf[f + 4] | es_buf[f + 5] << 8 | es_buf[f + 6] << 16;
					if (pcm_rate < 8000 || pcm_rate > 48000) {
						f++;
						continue;
					}
					len = TSRC_PCM_HDR + TSRC_PCM_SAMPLES * 4;
					ticks = (unsigned int)((uint64_t)TSRC_PCM_SAMPLES * 90000 / pcm_rate);
				} else if (es_buf[f] == 0xFF && (es_buf[f + 1] & 0xE6) == 0xE2 && mp3_header(es_buf + f, &mh)) {
					mp3f = 1;			/* Layer III */
					len = mh.bytes;
					ticks = (unsigned int)((uint64_t)mh.samples * 90000 / mh.rate);
				} else {
					if (es_buf[f] != 0xFF || (es_buf[f + 1] & 0xF4) != 0xF4 || !mp2_header(es_buf + f, &hd)) {	/* Layer II */
						f++;
						continue;
					}
					len = hd.bytes;
					ticks = (unsigned int)((uint64_t)hd.samples * 90000 / hd.rate);
				}
				if (!len || len > (aac ? 8192u + 3 : dts ? 8192u : pcmfmt ? 4104u : 4096u)) { f++; continue; }
				if (f + len > es_n)
					break;
				if (aac) {
					static const char *const prof[3] = { "lc", "he", "hev2" };

					audio_info(&said, a->lang, "aac", prof[aac_profile()], xh.rate,
						   (unsigned int)xh.channels, 0);
				} else if (dts) {
					audio_info(&said, a->lang, "dts", "core", 48000, 0, dts_kbps);
				} else if (ac3) {
					audio_info(&said, a->lang, ah.eac3 ? "eac3" : "ac3", NULL, ah.rate,
						   (unsigned int)ah.channels, ah.bitrate);
				} else if (pcmfmt) {
					audio_info(&said, a->lang, "pcm", NULL, pcm_rate, 2, 0);
				} else if (mp3f) {
					audio_info(&said, a->lang, "mp3", NULL, mh.rate, (unsigned int)mh.channels, mh.bitrate);
				} else {
					audio_info(&said, a->lang, "mp2", "layer2", hd.rate,
						   (unsigned int)hd.channels, hd.bitrate);
				}
				if (pts_at != (size_t)-1 && f >= pts_at) {
					fpts = pts;
					pts_at = (size_t)-1;
				} else if (have_next) {
					fpts = next_pts;
				} else {
					f += len;	/* nothing to place it by yet */
					continue;
				}
				next_pts = (fpts + ticks) & 0x1FFFFFFFFULL;
				have_next = 1;
				if (jumping) {
					int64_t left = pts_diff(jump_to, fpts);

					if (left > 0 && left < 20 * 90000) {
						f += len;
						continue;
					}
					jumping = 0;
					aclock_jump(&ck, pcm, fpts);
				}
				if (aclock_before(&ck, pcm, fpts, ticks, bypass) < 0) {
					;
				} else if (aac) {
					/* a broken frame comes out as silence: the timeline stays */
					pcm_out(pcm, pcm_in, xh.samples, xh.rate, res, live);
					frames++;
					aclock_after(&ck, pcm, fpts, ticks);
				} else if (dts) {
					/* IEC 61937 types 11 / 12 / 13: 512 / 1024 / 2048 samples a burst; the length code is in bits */
					memset(burst, 0, 8);		/* the header and the tail after the payload; the payload is written below */
					memset(burst + 8 + (len & ~1u), 0, dts_samples * 4 - 8 - (len & ~1u));
					burst[0] = 0x72; burst[1] = 0xF8; burst[2] = 0x1F; burst[3] = 0x4E;
					burst[4] = (uint8_t)(dts_samples == 512 ? 11 : dts_samples == 1024 ? 12 : 13);
					burst[6] = (uint8_t)(len * 8);
					burst[7] = (uint8_t)((len * 8) >> 8);
					for (size_t k = 0; k + 1 < len; k += 2) {	/* 16-bit words, byte-swapped against the stream */
						burst[8 + k] = es_buf[f + k + 1];
						burst[8 + k + 1] = es_buf[f + k];
					}
					pcm_write(pcm, (const int16_t *)burst, dts_samples);
					frames++;
					aclock_after(&ck, pcm, fpts, ticks);
				} else if (ac3 && !bypass) {
					/* a broken frame comes out as silence: the timeline stays */
					ac3_decode(es_buf + f, &ah, pcm_in);
					pcm_out(pcm, pcm_in, ah.samples, ah.rate, res, live);
					frames++;
					aclock_after(&ck, pcm, fpts, ticks);
				} else if (ac3) {
					memset(burst, 0, 8);
					memset(burst + 8 + (len & ~1u), 0, 6144 - 8 - (len & ~1u));
					burst[0] = 0x72; burst[1] = 0xF8; burst[2] = 0x1F; burst[3] = 0x4E;
					burst[4] = 1;		/* Pc data type: AC-3 */
					burst[6] = (uint8_t)(len * 8);
					burst[7] = (uint8_t)((len * 8) >> 8);
					/* IEC 61937 carries the payload as 16-bit words, byte-swapped against the stream */
					for (size_t k = 0; k + 1 < len && 8 + k + 1 < 6144; k += 2) {
						burst[8 + k] = es_buf[f + k + 1];
						burst[8 + k + 1] = es_buf[f + k];
					}
					pcm_write(pcm, (const int16_t *)burst, 1536);
					frames++;
					aclock_after(&ck, pcm, fpts, ticks);
				} else if (pcmfmt) {
					memcpy(pcm_in, es_buf + f + TSRC_PCM_HDR, TSRC_PCM_SAMPLES * 4);	/* (s16le; es_buf + f is not aligned) */
					pcm_out(pcm, pcm_in, TSRC_PCM_SAMPLES, pcm_rate, res, live);
					frames++;
					aclock_after(&ck, pcm, fpts, ticks);
				} else if (mp3f) {
					mp3_decode(es_buf + f, &mh, pcm_in);	/* a broken frame comes out as silence: the timeline stays */
					pcm_out(pcm, pcm_in, mh.samples, mh.rate, res, live);
					frames++;
					aclock_after(&ck, pcm, fpts, ticks);
				} else if (mp2_decode(es_buf + f, &hd, pcm_in) == 0) {
					pcm_out(pcm, pcm_in, hd.samples, hd.rate, res, live);
					frames++;
					aclock_after(&ck, pcm, fpts, ticks);
				}
				f += len;
			}
			memmove(es_buf, es_buf + f, es_n - f);
			es_n -= f;
			if (pts_at != (size_t)-1)
				pts_at = pts_at >= f ? pts_at - f : 0;
			if (es_full && !f && es_n) {
				/* a PES waits for room and the frames made none: what es_buf holds (a false frame start
				   waiting for bytes that will not come) goes, or the sound would stop here */
				es_n = 0;
				pts_at = (size_t)-1;
				bad_pes++;
			}
		}
	}
	audio_gone = 1;				/* (before the release: a hold set after it is undone by disp.c) */
	if (ck.sync && ck.state != 1)
		aclock_run(&ck, (int64_t)ck.end_pts);	/* the sound ended: the video finishes on a running clock */
	if (seek_req ? ioctl(pcm, SNDRV_PCM_IOCTL_DROP) < 0 : ioctl(pcm, SNDRV_PCM_IOCTL_DRAIN) < 0)	/* a seek: no need to play out */
		perror("tsplay: audio: DRAIN");
	close(pcm);
	if (bad_pes)
		printf("tsplay: audio: %lu false PES starts skipped (damaged stream)\n", bad_pes);
	printf("tsplay: audio: %lu frames played, %lu dropped (before the first picture or repeated), %lu clock holds, "
	       "%lu steers, %lu gaps, %lu ms silence, %lu video releases, %lu ms video skipped at the start\n", frames,
	       ck.dropped, ck.holds, ck.steers, ck.gaps, ck.silence_ms, ck.releases, ck.skipped_ms);
	pages_free(in, IN_SZ); pages_free(es_buf, ES_SZ); pages_free(pcm_in, PCM_IN_SZ); free(res); pages_free(burst, BURST_SZ); free(ck.zero);
	return NULL;
}
