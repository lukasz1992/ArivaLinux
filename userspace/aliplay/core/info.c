/* info.c: the source info lines (info.h).  One line of text per kind: the current one (for "info") and the one
   queued as an event; a newer line of the same kind replaces a queued one that was not sent yet (the latest state
   is what counts).  The events go out in the order they were published. */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "info.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char cur[INFO_KINDS][INFO_LINE];		/* "" unknown */
static char ev[INFO_KINDS][INFO_LINE];
static unsigned long ev_seq[INFO_KINDS];	/* 0: nothing queued; else the order of publication */
static unsigned long seq;
static int wake_fd = -1;

void info_set_wake(int fd)
{
	pthread_mutex_lock(&lock);
	wake_fd = fd;
	pthread_mutex_unlock(&lock);
}

/* a "key=value" appended to b[INFO_LINE] at *at; what does not fit is cut (the line stays one line) */
static void add(char *b, size_t *at, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (*at >= INFO_LINE - 1)
		return;
	va_start(ap, fmt);
	n = vsnprintf(b + *at, INFO_LINE - *at, fmt, ap);
	va_end(ap);
	if (n > 0)
		*at = *at + (size_t)n < INFO_LINE - 1 ? *at + (size_t)n : INFO_LINE - 1;
}

/* a value from a stream goes in only as a token: no spaces, nothing outside printable ASCII */
static int token_ok(const char *s)
{
	if (!s || !*s)
		return 0;
	for (; *s; s++)
		if (*s <= ' ' || *s > '~')
			return 0;
	return 1;
}

static void publish(int kind, const char *line)
{
	int wake = -1;

	pthread_mutex_lock(&lock);
	if (strcmp(cur[kind], line)) {
		memcpy(cur[kind], line, strlen(line) + 1);
		memcpy(ev[kind], line, strlen(line) + 1);
		ev_seq[kind] = ++seq;
		wake = wake_fd;
	}
	pthread_mutex_unlock(&lock);
	if (wake >= 0) {
		char one = 1;

		if (write(wake, &one, 1) < 0) {
			/* the pipe is full: a wakeup is pending anyway */
		}
	}
}

void info_video(const struct info_video *v)
{
	char b[INFO_LINE];
	size_t at = 0;

	add(b, &at, "video codec=%s", token_ok(v->codec) ? v->codec : "unknown");
	if (v->w && v->h)
		add(b, &at, " w=%u h=%u", v->w, v->h);
	if (v->coded_w && v->coded_h)
		add(b, &at, " coded_w=%u coded_h=%u", v->coded_w, v->coded_h);
	if (v->fps_num && v->fps_den) {
		/* three decimals, rounded: 24000/1001 is 23.976 */
		uint64_t mfps = ((uint64_t)v->fps_num * 1000 + v->fps_den / 2) / v->fps_den;

		add(b, &at, " fps=%lu.%03u", (unsigned long)(mfps / 1000), (unsigned int)(mfps % 1000));
	}
	add(b, &at, " fps_src=%s", token_ok(v->fps_src) ? v->fps_src : "none");
	if (token_ok(v->scan))
		add(b, &at, " scan=%s", v->scan);
	if (!(v->dar_w && v->dar_h) && v->sar_w && v->sar_h && v->w && v->h) {
		/* from the SAR: 16:9 or 4:3 when w * sar_w : h * sar_h is within 3 % of it (BT.601's 720 x 576 at 16:11
		   or 12:11 is 2.3 % off: the 16:9 / 4:3 picture is 702..704 of the 720 samples) */
		uint64_t x = (uint64_t)v->w * v->sar_w, y = (uint64_t)v->h * v->sar_h;
		uint64_t d169 = x * 9 > y * 16 ? x * 9 - y * 16 : y * 16 - x * 9;
		uint64_t d43 = x * 3 > y * 4 ? x * 3 - y * 4 : y * 4 - x * 3;

		if (d169 * 100 <= y * 16 * 3)
			add(b, &at, " aspect=16:9");
		else if (d43 * 100 <= y * 4 * 3)
			add(b, &at, " aspect=4:3");
		else
			add(b, &at, " aspect=sar%u:%u", v->sar_w, v->sar_h);
	} else if (v->dar_w == 16 && v->dar_h == 9)
		add(b, &at, " aspect=16:9");
	else if (v->dar_w == 4 && v->dar_h == 3)
		add(b, &at, " aspect=4:3");
	else if (v->sar_w && v->sar_h)
		add(b, &at, " aspect=sar%u:%u", v->sar_w, v->sar_h);
	else if (v->dar_w && v->dar_h)
		add(b, &at, " aspect=%u:%u", v->dar_w, v->dar_h);
	else
		add(b, &at, " aspect=unknown");
	if (v->sar_w && v->sar_h)
		add(b, &at, " sar=%u:%u", v->sar_w, v->sar_h);
	if (v->cp >= 0)
		add(b, &at, " cp=%d", v->cp);
	if (v->tc >= 0)
		add(b, &at, " tc=%d", v->tc);
	if (v->mc >= 0)
		add(b, &at, " mc=%d", v->mc);
	if (v->range >= 0)
		add(b, &at, " range=%s", v->range ? "full" : "limited");
	if (v->kbps_max)
		add(b, &at, " kbps_max=%lu", (unsigned long)v->kbps_max);
	if (token_ok(v->profile))
		add(b, &at, " profile=%s", v->profile);
	if (token_ok(v->level))
		add(b, &at, " level=%s", v->level);
	publish(INFO_VIDEO, b);
}

void info_audio(const struct info_audio *a)
{
	char b[INFO_LINE];
	size_t at = 0;

	add(b, &at, "audio codec=%s", token_ok(a->codec) ? a->codec : "unknown");
	if (a->rate)
		add(b, &at, " rate=%u", a->rate);
	if (a->ch)
		add(b, &at, " ch=%u", a->ch);
	if (a->kbps)
		add(b, &at, " kbps=%u", a->kbps);
	if (token_ok(a->profile))
		add(b, &at, " profile=%s", a->profile);
	if (token_ok(a->lang))
		add(b, &at, " lang=%.3s", a->lang);
	publish(INFO_AUDIO, b);
}

/* pool_bytes: what this source holds of the boot-time video pool, as the caller summed it (sinks/video/vmem.c) */
void info_kernel(const struct info_kernel *k)
{
	char b[INFO_LINE];
	size_t at = 0;

	add(b, &at, "kernel frames=%lu frame_bytes=%lu vbv_bytes=%lu vbv_ring_bytes=%lu ts_ring_bytes=%lu",
	    (unsigned long)k->frames, (unsigned long)k->frame_bytes, (unsigned long)k->vbv_bytes,
	    (unsigned long)k->vbv_ring_bytes, (unsigned long)k->ts_ring_bytes);
	add(b, &at, " au_records=%lu sc_records=%lu pool_bytes=%lu", (unsigned long)k->au_records,
	    (unsigned long)k->sc_records, (unsigned long)k->pool_bytes);
	publish(INFO_KERNEL, b);
}

void info_clear(void)
{
	pthread_mutex_lock(&lock);
	for (int i = 0; i < INFO_KINDS; i++)
		cur[i][0] = 0;
	pthread_mutex_unlock(&lock);
}

void info_reset(void)
{
	pthread_mutex_lock(&lock);
	for (int i = 0; i < INFO_KINDS; i++) {
		cur[i][0] = 0;
		ev_seq[i] = 0;
	}
	pthread_mutex_unlock(&lock);
}

int info_event(char *out, size_t n)
{
	int k = -1;

	if (!n)
		return 0;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < INFO_KINDS; i++)
		if (ev_seq[i] && (k < 0 || ev_seq[i] < ev_seq[k]))
			k = i;
	if (k >= 0) {
		snprintf(out, n, "%s", ev[k]);
		ev_seq[k] = 0;
	}
	pthread_mutex_unlock(&lock);
	return k >= 0;
}

int info_get(int kind, char *out, size_t n)
{
	int have;

	if (kind < 0 || kind >= INFO_KINDS || !n)
		return 0;
	pthread_mutex_lock(&lock);
	have = cur[kind][0] != 0;
	if (have)
		snprintf(out, n, "%s", cur[kind]);
	pthread_mutex_unlock(&lock);
	return have;
}

/* the ISO 639 language of PID pid from its ES descriptors in the PMT section s[len] (as parse_pmt walks it); out
   stays "" when there is none */
void info_pmt_lang(const uint8_t *s, unsigned int sec_len, uint16_t pid, char out[4])
{
	int len, pil;

	if (sec_len < 3 + 13 || s[0] != 2)
		return;
	len = ((s[1] & 0x0f) << 8) | s[2];
	if ((unsigned int)len + 3 > sec_len || len < 13)
		return;
	pil = ((s[10] & 0x0f) << 8) | s[11];
	if (pil > len - 13)
		return;
	s += 12 + pil;
	len -= 13 + pil;
	for (int i = 0; i + 5 <= len;) {
		int dl = ((s[i + 3] & 0x0f) << 8) | s[i + 4];

		if (i + 5 + dl > len)
			return;
		if ((((s[i + 1] & 0x1f) << 8) | s[i + 2]) == pid)
			for (int d = 0; d + 2 <= dl; d += 2 + s[i + 5 + d + 1]) {
				const uint8_t *e = s + i + 5 + d;

				if (d + 2 + e[1] > dl)
					break;
				/* ISO_639_language_descriptor: 3 letters (lower case in practice) and the audio type */
				if (e[0] == 0x0A && e[1] >= 4) {
					for (int k = 0; k < 3; k++)
						if (!((e[2 + k] >= 'a' && e[2 + k] <= 'z') || (e[2 + k] >= 'A' && e[2 + k] <= 'Z')))
							return;
					memcpy(out, e + 2, 3);
					out[3] = 0;
					return;
				}
			}
		i += 5 + dl;
	}
}
