/* parse_test.c: host test of the stream parsers with ASan/UBSan: the PSI of demux/ts.c (psi_feed, parse_pat,
   parse_pmt), pes_scan (demux/pes.c), the H.264 header parsers of sinks/video/avc.c (parse_sps, parse_pps,
   parse_slice: avc.c is included for its statics), the MPEG-1/2 headers of sinks/video/m2vplay.c (m2v_header) and
   the source info they report (core/info.c: "INFO video ..." lines, the audio one from the frame headers and the
   PMT language).  Real TS files first (the PIDs found are printed), then the same bytes mutated at random
   (PARSE_ROUNDS rounds, default 300).  Not in the target build.
   Build and run (from aliplay/):
     gcc -std=gnu11 -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all \
         -Idecoders -Idemux -Isources -Isinks/video -Isinks/audio -Icore -o /tmp/parse_test test/parse_test.c \
         demux/ts.c demux/pes.c core/state.c core/info.c sinks/video/avc_dpb.c sinks/video/disp.c \
         sinks/video/ring.c sinks/video/vmem.c sinks/video/hwdbg.c sinks/video/m2vplay.c decoders/audio_dec.c decoders/mp2.c \
         decoders/mp2_tab.c decoders/synth32.c decoders/ac3.c decoders/ac3_tab.c decoders/aac.c decoders/aac_sbr.c \
         decoders/aac_ps.c decoders/aac_tab.c decoders/mp3.c decoders/mp3_tab.c -lpthread
     /tmp/parse_test FILE.ts...  (exit 0 = no sanitizer report) */
#include "../sinks/video/avc.c"
#include "state.h"
#include "ts.h"
#include "pes.h"
#include "info.h"
#include "mp2.h"
#include "ac3.h"
#include "aac.h"
#include "audio_dec.h"

/* sinks/video/m2vplay.c */
void m2v_reset(void);
void m2v_header(unsigned int code, const uint8_t *hdr, size_t len);

static uint32_t rnd = 12345;

static uint32_t next_rnd(void)
{
	rnd = rnd * 1103515245u + 12345u;
	return rnd >> 8;
}

static char g_lang[4];		/* the picked audio PID's language (psi_run) */

/* the PSI loop of core/play.c on n packets */
static void psi_run(const uint8_t *d, size_t n, int print)
{
	struct psi *pat = calloc(2, sizeof(*pat)), *pmt = pat + 1;

	nstreams = 0;
	pmt_pid = 0xffff;
	pcr_pid = 0x1fff;
	(void)print;			/* (the parsers always print now; stdout is not looked at) */
	for (size_t i = 0; i + TS <= n; i += TS) {
		const uint8_t *pkt = d + i;

		if (pkt[0] != 0x47) continue;
		if (pid_of(pkt) == 0 && psi_feed(pat, pkt)) parse_pat(pat->buf, pat->len);
		if (pmt_pid != 0xffff && pid_of(pkt) == pmt_pid && psi_feed(pmt, pkt)) {
			parse_pmt(pmt->buf, pmt->len);
			if (nstreams) {
				g_lang[0] = 0;
				info_pmt_lang(pmt->buf, pmt->len, pick(1), g_lang);
				break;
			}
		}
	}
	if (print)
		printf("  PMT 0x%04x PCR 0x%04x streams %d video 0x%04x audio 0x%04x\n", pmt_pid, pcr_pid, nstreams, pick(0),
		       pick(1));
	free(pat);
}

/* the PID's PES payload (the elementary stream), at most max bytes */
static size_t video_es(const uint8_t *d, size_t n, uint16_t vpid, uint8_t *es_out, size_t max)
{
	size_t o = 0;

	for (size_t i = 0; i + TS <= n && o + TS <= max; i += TS) {
		const uint8_t *pkt = d + i, *b;
		unsigned int len;

		if (pkt[0] != 0x47 || pid_of(pkt) != vpid || !(b = body(pkt, &len)))
			continue;
		if (pusi(pkt)) {
			if (len < 9 || b[0] || b[1] || b[2] != 1 || 9u + b[8] > len)
				continue;
			len -= 9u + b[8];
			b += 9 + b[8];
		}
		memcpy(es_out + o, b, len);
		o += len;
	}
	return o;
}

/* every NAL of es[n] through the header parsers, as avc_play takes them */
static unsigned int avc_run(const uint8_t *e, size_t n, int print)
{
	static struct sps s, t;
	static struct pps *ppss[256];
	unsigned int slices = 0, sps_n = 0;
	static uint8_t rbsp[RBSP_MAX];

	memset(&s, 0, sizeof(s));
	for (size_t at = 0; at + 4 < n;) {
		size_t next = at + 3, rlen = 0;
		struct bitrd b = { 0 };
		struct slice sl;

		if (e[at] || e[at + 1] || e[at + 2] != 1) { at++; continue; }
		while (next + 3 < n && !(!e[next] && !e[next + 1] && e[next + 2] == 1))
			next++;
		if (next + 3 >= n)
			next = n;
		for (size_t i = 0; i < next - at && rlen < RBSP_MAX; i++) {
			if (i >= 4 && e[at + i] == 3 && !e[at + i - 1] && !e[at + i - 2])
				continue;
			rbsp[rlen++] = e[at + i];
		}
		b.p = rbsp + 4;
		b.len = rlen > 4 ? rlen - 4 : 0;
		b.bit = 0;
		switch (e[at + 3] & 0x1F) {
		case 7:
			if (!parse_sps(&b, &t)) {
				avc_info(&t);		/* as avc_play */
				s = t;
				sps_n++;
			}
			break;
		case 8: {
			struct pps np = { 0 };
			int id = parse_pps(&b, &np, &s);

			if (id >= 0 && (ppss[id] || (ppss[id] = malloc(sizeof(np)))))
				*ppss[id] = np;
			break;
		}
		case 1: case 5:
			if (s.mbw && !parse_slice(&b, &s, ppss, e[at + 3] & 0x1F, (e[at + 3] >> 5) & 3, &sl))
				slices++;
			break;
		}
		at = next;
	}
	if (print)
		printf("  H.264: %u SPS taken (%ux%u), %u slice headers parsed\n", sps_n, s.w, s.h, slices);
	for (int i = 0; i < 256; i++) {
		free(ppss[i]);
		ppss[i] = NULL;
	}
	return slices;
}

/* every MPEG-1/2 start code of e[n] whose header m2v_play parses goes through m2v_header (as m2v_play: len up to
   the next start code) */
static unsigned int m2v_run(const uint8_t *e, size_t n, int print)
{
	unsigned int seqs = 0;

	m2v_reset();
	for (size_t at = 0; at + 4 < n;) {
		size_t next = at + 3;
		unsigned int code;

		if (e[at] || e[at + 1] || e[at + 2] != 1) { at++; continue; }
		while (next + 3 < n && !(!e[next] && !e[next + 1] && e[next + 2] == 1))
			next++;
		if (next + 3 >= n)
			break;		/* (m2v_play waits for the rest; a header needs its bytes) */
		code = e[at + 3];
		if (code == 0xB3 || code == 0xB5 || code == 0x00) {
			m2v_header(code, e + at + 4, next > at + 4 ? next - at - 4 : 0);
			seqs += code == 0xB3;
		}
		at = next;
	}
	if (print)
		printf("  MPEG video: %u sequence headers\n", seqs);
	return seqs;
}

/* the audio thread's "event info audio" (core/audio.c) for the first frame of the audio PID's stream e[n] */
static void audio_run(const uint8_t *e, size_t n, int type)
{
	static int16_t pcm[2 * AAC_MAX_SAMPLES];
	struct info_audio a = { 0 };

	snprintf(a.lang, sizeof(a.lang), "%s", g_lang);
	for (size_t f = 0; f + 8 <= n; f++) {
		struct mp2_header hd;
		struct ac3_header ah;
		struct aac_header xh;

		if (type == 0x0f || type == 0x11) {
			static const char *const prof[3] = { "lc", "he", "hev2" };
			int at_latm = e[f] == 0x56 && (e[f + 1] & 0xE0) == 0xE0;
			int at_adts = e[f] == 0xFF && (e[f + 1] & 0xF6) == 0xF0;
			int r;

			if ((!at_latm && !at_adts) || !aac_sync(e + f, n - f, at_latm, &xh) || !xh.bytes ||
			    f + xh.bytes > n)
				continue;
			r = aac_decode(e + f, &xh, pcm);
			if (r == 1 || !xh.rate || !xh.samples) {
				f += xh.bytes - 1;
				continue;
			}
			a.codec = "aac";
			a.profile = prof[aac_profile()];
			a.rate = xh.rate;
			a.ch = (unsigned int)xh.channels;
		} else if (type == 0x81 || type == 0x87) {
			if (e[f] != 0x0B || e[f + 1] != 0x77 || !ac3_header(e + f, n - f, &ah) ||
			    (ah.eac3 && (ah.dependent || ah.substream)))
				continue;
			a.codec = ah.eac3 ? "eac3" : "ac3";
			a.rate = ah.rate;
			a.ch = (unsigned int)ah.channels;
			a.kbps = ah.bitrate;
		} else if (type == 0x03 || type == 0x04) {
			if (e[f] != 0xFF || (e[f + 1] & 0xF4) != 0xF4 || !mp2_header(e + f, &hd))
				continue;
			a.codec = "mp2";
			a.profile = hd.layer == 1 ? "layer1" : "layer2";
			a.rate = hd.rate;
			a.ch = (unsigned int)hd.channels;
			a.kbps = hd.bitrate;
		} else {
			return;
		}
		info_audio(&a);
		return;
	}
}

static void pes_run(const uint8_t *d, size_t n)
{
	static uint8_t es_buf[32768];
	size_t es_n = 0, pts_at = (size_t)-1;
	uint64_t pts;
	unsigned long bad = 0;
	int full;

	for (size_t at = 0; at < n;) {
		size_t used = pes_scan(d + at, n - at, es_buf, &es_n, sizeof(es_buf), &pts, &pts_at, &bad, &full);

		if (full || !used) {
			es_n = 0;		/* (as the frames would take it) */
			if (!used)
				at++;
		}
		at += used;
	}
}

int main(int argc, char **argv)
{
	enum { MAXF = 24 << 20 };
	uint8_t *d = malloc(MAXF), *m = malloc(MAXF), *e = malloc(8 << 20);
	int ROUNDS = getenv("PARSE_ROUNDS") ? atoi(getenv("PARSE_ROUNDS")) : 300;

	if (audio_dec_open())
		return 2;
	for (int a = 1; a < argc; a++) {
		FILE *f = fopen(argv[a], "rb");
		size_t n, en;
		uint16_t vpid;
		int vtype, mpeg;
		char line[INFO_LINE];

		if (!f) { perror(argv[a]); return 2; }
		n = fread(d, 1, MAXF, f);
		fclose(f);
		printf("%s: %zu bytes\n", argv[a], n);
		info_reset();
		psi_run(d, n, 1);
		vpid = pick(0);
		vtype = type_of(vpid);
		mpeg = vtype == 0x01 || vtype == 0x02;
		en = vtype == 0x1b || mpeg ? video_es(d, n, vpid, e, 8 << 20) : 0;
		if (en && mpeg)
			m2v_run(e, en, 1);
		else if (en)
			avc_run(e, en, 1);
		if (pick(1)) {
			size_t an = video_es(d, n, pick(1), m, 4 << 20);

			aac_reset();
			ac3_reset();
			audio_run(m, an, type_of(pick(1)));
		}
		for (int k = 0; k < INFO_KINDS; k++)
			if (info_get(k, line, sizeof(line)))
				printf("  INFO %s\n", line);
		pes_run(d, n < (4u << 20) ? n : 4u << 20);
		/* mutated: a few random bytes per 188 changed, or a whole packet of noise */
		for (int r = 0; r < ROUNDS; r++) {
			size_t mn = n < (2u << 20) ? n : 2u << 20;

			memcpy(m, d, mn);
			for (size_t i = 0; i < mn / 64; i++)
				m[next_rnd() % mn] = (uint8_t)next_rnd();
			psi_run(m, mn, 0);
			pes_run(m, mn < (256u << 10) ? mn : 256u << 10);
			if (en) {
				size_t k = en < (1u << 20) ? en : 1u << 20;

				memcpy(m, e, k);
				for (size_t i = 0; i < k / 256 + 1; i++)
					m[next_rnd() % k] = (uint8_t)next_rnd();
				if (mpeg)
					m2v_run(m, k, 0);
				else
					avc_run(m, k, 0);
			}
		}
		printf("  %d mutated rounds: no sanitizer report\n", ROUNDS);
	}
	free(d); free(m); free(e);
	audio_dec_close();
	return 0;
}
