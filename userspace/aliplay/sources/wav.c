/* wav.c: a WAV (RIFF, integer PCM) file as TS (tsrc.h).  The samples go out as stereo s16le "APCM" frames (tsrc.h,
   TSRC_PCM_*): 8 bit unsigned -> s16, 24 / 32 bit -> the top 16 bits, mono -> both channels, more than two channels ->
   the front pair.  Rates 88200 / 96000 / 176400 / 192000 are decimated by 2 / 2 / 4 / 4 (averaging the samples of each
   group).  Integer only; the buffers are on the heap (33 KiB + 4 KiB). */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "tsrc.h"
#include "tsmux.h"
#include "tsutil.h"
#include "pages.h"

#define FRAME_BYTES	(TSRC_PCM_HDR + 4 * TSRC_PCM_SAMPLES)	/* one APCM frame: 4104 bytes */
#define FRAMES_PER_PES	7	/* 7 x 4104 B = 28728: a PES payload must fit the audio decoder's 32 KiB ES buffer (core/audio.c) */
#define PCM_BUF		(FRAMES_PER_PES * FRAME_BYTES)
#define IN_BUF		4096

struct wavsrc {
	struct tsrc base;
	struct tsmux mux;
	uint8_t *ib;			/* input: whole sample frames from in_idx */
	uint8_t *pcm;			/* the payload of the PES in progress */
	uint64_t data_start;		/* file offset of the data chunk */
	uint64_t in_frames;		/* sample frames in the data chunk */
	uint64_t out_frames;		/* APCM frames: ceil(in_frames / (dec * 1024)) */
	uint64_t n;			/* the next APCM frame to put in a PES (PTS counter) */
	uint64_t in_idx;		/* the next input sample frame */
	size_t ib_len, ib_pos;
	uint32_t rate;			/* the output rate (the APCM header) */
	unsigned ch, bps, dec, bpf;	/* channels, bytes per sample, decimation, bytes per input sample frame */
	/* the PES in progress */
	int pes_open;
	struct tspes pes;
	size_t pcm_len, pcm_off;
	uint64_t pes_n;			/* its first frame */
	unsigned pes_frames;
	struct tsclock clk;		/* the PSI / PCR cadence */
};

static uint64_t pts_of(const struct wavsrc *m, uint64_t f)
{
	return TSRC_ORIGIN + f * 1024u * 90000u / m->rate;
}

/* a sample of bps bytes (little endian) as s16 */
static int sample(const uint8_t *p, unsigned bps)
{
	int v;

	switch (bps) {
	case 1:
		return ((int)p[0] - 128) * 256;
	case 2:
		v = p[0] | p[1] << 8;
		break;
	case 3:
		v = p[1] | p[2] << 8;
		break;
	default:
		v = p[2] | p[3] << 8;
		break;
	}
	return v >= 0x8000 ? v - 0x10000 : v;
}

/* the next input sample frame as stereo s16 (zeros past the end of the data) */
static int in_next(struct wavsrc *m, int *l, int *r)
{
	const uint8_t *p;

	if (m->in_idx >= m->in_frames) {
		*l = *r = 0;
		return 0;
	}
	if (m->ib_pos >= m->ib_len) {
		uint64_t left = m->in_frames - m->in_idx;
		size_t nfr = IN_BUF / m->bpf, want;
		ssize_t got;

		if (nfr > left)
			nfr = (size_t)left;
		want = nfr * m->bpf;
		got = pread(m->base.fd, m->ib, want, (off_t)(m->data_start + m->in_idx * m->bpf));
		if (got != (ssize_t)want) {
			if (got >= 0)
				errno = EIO;
			return -1;
		}
		m->ib_len = want;
		m->ib_pos = 0;
	}
	p = m->ib + m->ib_pos;
	*l = sample(p, m->bps);
	*r = m->ch > 1 ? sample(p + m->bps, m->bps) : *l;
	m->ib_pos += m->bpf;
	m->in_idx++;
	return 0;
}

static void put16(uint8_t *p, int v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

/* nf APCM frames into pcm (the PES payload) */
static int gen_pes(struct wavsrc *m, unsigned nf)
{
	unsigned f, i, d;

	for (f = 0; f < nf; f++) {
		uint8_t *o = m->pcm + f * FRAME_BYTES;

		o[0] = 'A';
		o[1] = 'P';
		o[2] = 'C';
		o[3] = 'M';
		o[4] = (uint8_t)m->rate;
		o[5] = (uint8_t)(m->rate >> 8);
		o[6] = (uint8_t)(m->rate >> 16);
		o[7] = 0;
		for (i = 0; i < TSRC_PCM_SAMPLES; i++) {
			int sl = 0, sr = 0, l, r;

			for (d = 0; d < m->dec; d++) {
				if (in_next(m, &l, &r) < 0)
					return -1;
				sl += l;
				sr += r;
			}
			put16(o + TSRC_PCM_HDR + 4 * i, sl / (int)m->dec);
			put16(o + TSRC_PCM_HDR + 4 * i + 2, sr / (int)m->dec);
		}
	}
	m->pcm_len = nf * FRAME_BYTES;
	return 0;
}

static void rewind_to(struct wavsrc *m, uint64_t f)
{
	m->n = f;
	m->in_idx = f * 1024u * m->dec;
	m->ib_len = m->ib_pos = 0;
	m->pes_open = 0;
	m->clk.psi_sent = 0;
	m->clk.pcr_sent = 0;
}

static ssize_t wav_read(struct tsrc *s, uint8_t *buf, size_t max)
{
	struct wavsrc *m = (struct wavsrc *)s;
	size_t used = 0;

	if (max < 4096) {
		errno = EINVAL;
		return -1;
	}
	for (;;) {
		if (!m->pes_open) {
			unsigned nf;

			if (m->n >= m->out_frames)
				break;
			nf = m->out_frames - m->n < FRAMES_PER_PES ? (unsigned)(m->out_frames - m->n) : FRAMES_PER_PES;
			if (gen_pes(m, nf) < 0)
				return used ? (ssize_t)used : -1;
			m->pes_open = 1;
			m->pcm_off = 0;
			m->pes_n = m->n;
			m->pes_frames = nf;
			tspes_begin(&m->pes, &m->mux, TSMUX_AUDIO_PID, 0xc0, (int64_t)pts_of(m, m->n),
				    (int64_t)pts_of(m, m->n), (uint32_t)m->pcm_len);
		}
		/* the payload in chunks of whole packets; PSI and PCR go in between when due (the PCR of the frame that
		   the next byte belongs to) */
		while (m->pcm_off < m->pcm_len) {
			uint64_t f = m->pes_n + m->pcm_off / FRAME_BYTES;
			size_t in = m->pcm_off % FRAME_BYTES;
			/* the time of the next sample (the PCR cadence is ~100 ms even when a frame is longer) */
			int64_t fp = (int64_t)pts_of(m, f) +
				     (in > TSRC_PCM_HDR ? (int64_t)((in - TSRC_PCM_HDR) / 4) * 90000 / m->rate : 0);
			int psi = tsclock_psi_due(&m->clk, fp);
			int pcr = tsclock_pcr_due(&m->clk, fp, 9000);
			size_t room = max - used, avail, cnt;

			if (room < (psi ? 376u : 0u) + (pcr ? 188u : 0u) + 188u)
				break;
			if (psi) {
				used += tsmux_psi(&m->mux, buf + used, 0, 0x80);
				m->clk.psi_sent = 1;
				m->clk.psi_at = fp;
				room -= 376;
			}
			if (pcr) {
				used += tsmux_pcr(&m->mux, buf + used, (uint64_t)(fp - 45000));
				m->clk.pcr_sent = 1;
				m->clk.pcr_at = fp;
				room -= 188;
			}
			avail = room / 188;
			cnt = avail * 184 - m->pes.held;
			if (cnt > 8 * 184)		/* ~8 ms of audio per chunk: the PCR cadence (tsrc.h) */
				cnt = 8 * 184;
			if (cnt > m->pcm_len - m->pcm_off)
				cnt = m->pcm_len - m->pcm_off;
			used += tspes_put(&m->pes, buf + used, m->pcm + m->pcm_off, cnt);
			m->pcm_off += cnt;
		}
		if (m->pcm_off < m->pcm_len)
			break;				/* out of room: the rest next time */
		if (m->pes.held) {			/* the last packet of the PES */
			if (max - used < 188)
				break;
			used += tspes_end(&m->pes, buf + used);
		}
		m->pes_open = 0;
		m->n += m->pes_frames;
	}
	return (ssize_t)used;
}

static int64_t wav_seek(struct tsrc *s, int64_t ms)
{
	struct wavsrc *m = (struct wavsrc *)s;
	uint64_t f;

	if (ms < 0)
		return -1;
	f = (uint64_t)ms * m->rate / (1000u * 1024u);	/* the frame holding sample ms * rate / 1000 */
	if (f > m->out_frames)
		f = m->out_frames;
	rewind_to(m, f);
	return (int64_t)(f * 1024u * 1000u / m->rate);
}

static void wav_close(struct tsrc *s)
{
	struct wavsrc *m = (struct wavsrc *)s;

	pages_free(m->ib, IN_BUF);
	free(m->pcm);
	close(s->fd);
	free(m);
}

static const struct tsrc_ops wav_ops = { .read = wav_read, .seek = wav_seek, .close = wav_close };

struct tsrc *tsrc_wav_open(int fd)
{
	struct stat st;
	struct wavsrc *m;
	uint8_t h[12], ch[8], fmt[40];
	uint64_t size, off = 12, body, dsz = 0, dur;
	uint32_t tag, chans, bits, rate_in, dec = 1;
	int have_fmt = 0, have_data = 0;

	tsrc_err = NULL;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode))
		return NULL;
	size = (uint64_t)st.st_size;
	if (size < 12 || pread(fd, h, 12, 0) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4))
		return NULL;
	while (off + 8 <= size) {
		uint64_t csz;

		if (pread(fd, ch, 8, (off_t)off) != 8) {
			tsrc_err = "WAV: read error";
			return NULL;
		}
		csz = rd32le(ch + 4);
		body = off + 8;
		if (!memcmp(ch, "fmt ", 4)) {
			size_t n;

			if (csz < 16 || body + csz > size) {
				tsrc_err = "WAV: bad fmt chunk";
				return NULL;
			}
			n = csz < sizeof(fmt) ? (size_t)csz : sizeof(fmt);
			if (pread(fd, fmt, n, (off_t)body) != (ssize_t)n) {
				tsrc_err = "WAV: read error";
				return NULL;
			}
			tag = rd16le(fmt);
			chans = rd16le(fmt + 2);
			rate_in = rd32le(fmt + 4);
			bits = rd16le(fmt + 14);
			if (tag == 0xfffe) {		/* WAVE_FORMAT_EXTENSIBLE: the sub-format GUID starts at 24 */
				if (n < 40) {
					tsrc_err = "WAV: bad fmt chunk";
					return NULL;
				}
				if (rd16le(fmt + 24) != 1) {
					tsrc_err = "WAV is not PCM";
					return NULL;
				}
			} else if (tag != 1) {
				tsrc_err = "WAV is not PCM";
				return NULL;
			}
			if (chans < 1 || chans > 8 || (bits != 8 && bits != 16 && bits != 24 && bits != 32)) {
				tsrc_err = "WAV: channels or sample size not supported";
				return NULL;
			}
			if (rate_in >= 8000 && rate_in <= 48000) {
				dec = 1;
			} else if (rate_in == 88200 || rate_in == 96000) {
				dec = 2;
			} else if (rate_in == 176400 || rate_in == 192000) {
				dec = 4;
			} else {
				tsrc_err = "sample rate not supported";
				return NULL;
			}
			have_fmt = 1;
		} else if (!memcmp(ch, "data", 4)) {
			if (!have_fmt) {
				tsrc_err = "WAV: data before fmt";
				return NULL;
			}
			dsz = csz;
			if (dsz == 0 || dsz == 0xffffffffu || body + dsz > size)
				dsz = size - body;
			have_data = 1;
			break;
		}
		off = body + csz + (csz & 1);
	}
	if (!have_fmt || !have_data) {
		tsrc_err = "WAV without fmt or data chunk";
		return NULL;
	}

	m = calloc(1, sizeof(*m));
	if (!m) {
		tsrc_err = "WAV: out of memory";
		return NULL;
	}
	m->ib = pages_alloc(IN_BUF);
	m->pcm = malloc(PCM_BUF);
	if (!m->ib || !m->pcm) {
		pages_free(m->ib, IN_BUF);
		free(m->pcm);
		free(m);
		tsrc_err = "WAV: out of memory";
		return NULL;
	}
	m->base.fd = fd;
	m->ch = (unsigned)chans;
	m->bps = (bits + 7) / 8;
	m->bpf = m->ch * m->bps;
	m->dec = dec;
	m->rate = rate_in / dec;
	m->data_start = body;
	m->in_frames = dsz / m->bpf;
	m->out_frames = (m->in_frames + (uint64_t)dec * 1024 - 1) / ((uint64_t)dec * 1024);
	dur = dsz * 1000 / ((uint64_t)m->bpf * rate_in);
	rewind_to(m, 0);

	m->base.ops = &wav_ops;
	m->base.duration_ms = (int64_t)dur;
	m->base.origin = TSRC_ORIGIN;
	m->base.name = "wav";
	return &m->base;
}
