/* tv.c: zapping.  The PIDs of the channel list are played at once; the PMT then corrects them if they changed.  The
 * EIT of the tuned transponder fills a small cache of present and following events, the TDT sets the clock. */
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include "tv.h"
#include "rec.h"
#include "ui.h"
#include "../dvb/fe_net.h"
#include "../dvb/epg.h"
#include "../dvb/sub.h"
#include "../dvb/ttx.h"
#include "../svc/player.h"
#include "../svc/softcam.h"
#include "mem.h"
#include "logo.h"

#define EPG 40

struct channel *tv_current;

static struct epg { uint16_t sid; uint8_t have; struct si_event ev[2]; } *epg;
static int nepg;
static uint32_t serial, tuned_at, locked_at;
static struct tp tuned;
static int is_tuned, no_signal, clock_set;
static uint32_t clock_at;
#define CLOCK_AGE (6 * 3600000u)	/* the satellite's time is taken again after this */
static struct dvb_filter *f_pat, *f_eit, *f_pmt, *f_tdt, *f_ttx, *f_sch[2], *f_sub;
static uint32_t sub_tried;
static uint32_t sub_of, sub_until, sub_serial;	/* PID and page decoded; when the page goes */
static const uint8_t *sub_wait;			/* a packet read before its time */
static int sub_wait_len, sub_on;
static uint8_t *wanted;		/* service ids of the channel list: 8192 bytes of bits */
static uint32_t *seen;		/* the schedule sections read: their CRCs, SEEN of them */
#define SEEN 2048
#define WAYS 4			/* places a CRC may be in: two that share a set keep both */

/* 1: read before; else it is from now on */
static int was_seen(uint32_t crc)
{
	uint32_t *set = &seen[(crc & (SEEN / WAYS - 1)) * WAYS];
	int i;

	for (i = 0; i < WAYS; i++)
		if (set[i] == crc)
			return 1;
	memmove(set + 1, set, (WAYS - 1) * sizeof(*set));
	set[0] = crc;
	return 0;
}
static uint32_t ttx_of;		/* service and PID the teletext store holds */
static uint16_t playing_v, playing_a;
static int tune_failed, switch_told;	/* dvb_tune() refused; the DiSEqC switch was told a second time */
static uint32_t tune_tried;
/* the PMT is read once, on the way in: what it says is played and kept in the list.  A change while the channel is
 * watched waits for the next zap */
#define PMT_MISSING	3000		/* locked, and none came: the PAT is asked where it is */
#define PAT_AGAIN	15000
static uint32_t pmt_since, pat_tried;	/* the filter opened; the PAT asked */
static int pmt_known;

static uint32_t ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)t.tv_sec * 1000u + (uint32_t)(t.tv_nsec / 1000000);
}

void tv_epg_abort(void);
static void schedule(struct dvb_filter *f, uint8_t *sec);

static void close_filters(void)
{
	dvb_filter_close(f_pat);
	dvb_filter_close(f_eit);
	dvb_filter_close(f_pmt);
	dvb_filter_close(f_tdt);
	dvb_filter_close(f_ttx);
	dvb_filter_close(f_sch[0]);
	dvb_filter_close(f_sch[1]);
	dvb_filter_close(f_sub);
	f_sub = NULL;
	sub_of = 0;
	sub_wait = NULL;
	if (sub_on) {
		sub_on = 0;
		sub_serial++;
	}
	f_pat = f_eit = f_pmt = f_tdt = f_ttx = f_sch[0] = f_sch[1] = NULL;
}

/* channel.audio: bit 7 = chosen by hand.  channel.sub: 0 no choice, SUB_OFF, else chosen */
#define CHOSEN	0x80
#define SUB_OFF	255

/* the first track in one of the two preferred languages; -1: none */
static int preferred(const struct si_track *t, int n, const char *first, const char *second)
{
	/* as in the settings: Polish, English, German, French, none */
	static const char *const code[4][2] = { { "pol", "pol" }, { "eng", "eng" }, { "ger", "deu" }, { "fre", "fra" } };
	const char *name[2] = { first, second };
	int def[2], k, i;

	/* audio, when none was chosen: the language of the menus if it is one of these, else English */
	for (def[0] = 3; def[0] > 0; def[0]--)
		if (!strcmp(ui_language_iso(), code[def[0]][0]) || !strcmp(ui_language_iso(), code[def[0]][1]))
			break;
	if (def[0] == 0 && strcmp(ui_language_iso(), "pol"))
		def[0] = 1;
	def[0] = db_get(name[0], first[0] == 's' ? 4 : def[0]);
	def[1] = db_get(name[1], name[1][0] == 's' ? 4 : 1);
	for (k = 0; k < 2; k++)
		for (i = 0; def[k] >= 0 && def[k] < 4 && i < n; i++)
			if (!strcmp(t[i].lang, code[def[k]][0]) || !strcmp(t[i].lang, code[def[k]][1]))
				return i;
	return -1;
}

int tv_audio(const struct channel *c)
{
	int i = c->audio & CHOSEN ? c->audio & ~CHOSEN : preferred(c->es.audio, c->es.naudio, "audio1", "audio2");

	if (i < 0)
		i = c->audio & ~CHOSEN;		/* the one the scan picked */
	return i < c->es.naudio ? i : 0;
}

int tv_sub(const struct channel *c)
{
	if (c->sub == SUB_OFF)
		return 0;
	if (c->sub && c->sub <= c->es.nsubs)
		return c->sub;
	return preferred(c->es.subs, c->es.nsubs, "sub1", "sub2") + 1;
}

void tv_choose_audio(struct channel *c, int i)
{
	c->audio = CHOSEN | i;
}

void tv_choose_sub(struct channel *c, int i)
{
	c->sub = i ? i : SUB_OFF;
}

/* teletext is collected while the channel is watched, so that the pages are there when asked for */
static const struct channel *sealed;	/* locked, tuned only to be recorded: not shown until the PIN is given */

static void teletext(const struct channel *c)
{
	const char *lang = "";
	uint32_t of = (uint32_t)c->sid << 16 | c->es.txt_pid;
	int i;

	if (c == sealed)		/* no subtitles of it either */
		return;
	for (i = 0; i < c->es.nsubs; i++)
		if (c->es.subs[i].kind == 1)
			lang = c->es.subs[i].lang;
	if (!lang[0])
		lang = ui_language_iso();
	if (of != ttx_of) {
		ttx_of = of;
		ttx_reset(lang);
		dvb_filter_close(f_ttx);
		f_ttx = NULL;
	}
	if (c->es.txt_pid && !f_ttx)
		f_ttx = dvb_pes_open(c->es.txt_pid);
}

/* DVB subtitles of the chosen track: a display set is taken over when the programme clock reaches its time stamp */
static void subtitles(void)
{
	const struct channel *c = tv_current;
	int chosen = tv_sub(c);
	const struct si_track *t = chosen && c->es.subs[chosen - 1].kind == 0 ? &c->es.subs[chosen - 1] : NULL;
	uint32_t of = t ? (uint32_t)t->pid << 16 | t->page : 0;
	int i;

	/* (a filter that could not be opened is asked for again a while later) */
	if (of != sub_of || (of && !f_sub && ms() - sub_tried > 2000)) {
		sub_tried = ms();
		sub_of = of;
		dvb_filter_close(f_sub);
		f_sub = t ? dvb_pes_open(t->pid) : NULL;
		sub_reset(t ? t->page : 0);
		sub_wait = NULL;
		sub_on = 0;
		sub_serial++;
	}
	for (i = 0; i < 4; i++) {
		uint64_t stc, pts;

		if (!sub_wait && (sub_wait_len = dvb_pes_read(f_sub, &sub_wait)) <= 0) {
			sub_wait = NULL;
			break;
		}
		if (sub_wait_len > 14 && (sub_wait[7] & 0x80) && !dvb_stc(f_sub, &stc)) {
			const uint8_t *p = sub_wait + 9;
			int64_t ahead;

			pts = (uint64_t)(p[0] >> 1 & 7) << 30 | p[1] << 22 | (p[2] >> 1) << 15 | p[3] << 7 | p[4] >> 1;
			ahead = (int64_t)((pts - stc) << 31) >> 31;	/* 33 bit clocks */
			if (ahead > 0 && ahead < 10 * 90000)
				break;
		}
		if (sub_pes(sub_wait, sub_wait_len)) {
			sub_on = 1;
			sub_serial++;
			sub_until = ms() + 1000 * (sub_timeout() ? sub_timeout() : 10);
		}
		sub_wait = NULL;
	}
	if (sub_on && (int32_t)(ms() - sub_until) > 0) {
		sub_on = 0;
		sub_serial++;
	}
}

uint32_t tv_subtitle_serial(void)
{
	return sub_serial;
}

int tv_subtitle_shown(void)
{
	return sub_on;
}

static uint16_t audio_pid(const struct channel *c)
{
	return c->es.naudio ? c->es.audio[tv_audio(c)].pid : 0;
}

#define NET_RESERVE 1000		/* ms the player collects first from the virtual tuner: the network stops for moments */
static uint32_t played_at;	/* when the player was last told to */
static int held;		/* paused for timeshift: nothing is played */

static void play(void)
{
	const struct channel *c = tv_current;

	if (held || c == sealed)
		return;
	playing_v = c->es.vpid;
	playing_a = audio_pid(c);
	played_at = ms();
	player_live(playing_v, playing_a, c->pmt, db_get("passthrough", 0),
		    net_tuner() ? NET_RESERVE : 0);
}

#define ECMS 12

static int add_pids(const struct channel *c, uint16_t *p)
{
	int i, n = 0;

	p[n++] = c->pmt;
	p[n++] = c->es.pcr;
	p[n++] = c->es.vpid;
	p[n++] = c->es.txt_pid;
	for (i = 0; i < c->es.naudio; i++)
		p[n++] = c->es.audio[i].pid;
	for (i = 0; i < c->es.nsubs; i++)
		p[n++] = c->es.subs[i].pid;
	return n;
}

/* all of a channel's streams at once: another sound or the teletext needs no new stream then.  Those of the one being
 * recorded stay too; pmt: the section, for what a softcam reads (svc/softcam.c), or NULL */
static void channel_pids(const struct channel *c, const uint8_t *pmt, int len)
{
	static struct ecm { uint16_t sid, n, pid[ECMS]; } seen_ecm, rec_ecm;
	uint16_t p[2 * (4 + SI_AUDIO + SI_SUBS + ECMS) + 2];
	const struct channel *r = rec_active() ? rec_channel() : NULL;
	int n = add_pids(c, p);

	if (pmt) {
		seen_ecm.sid = c->sid;
		seen_ecm.n = si_ca_pids(pmt, len, seen_ecm.pid, ECMS);
	}
	if (seen_ecm.sid == c->sid) {
		memcpy(p + n, seen_ecm.pid, seen_ecm.n * sizeof(p[0]));
		n += seen_ecm.n;
	}
	if (r && r->sid == seen_ecm.sid)
		rec_ecm = seen_ecm;
	if (r && r != c && tp_equal(&r->tp, &c->tp)) {
		n += add_pids(r, p + n);
		if (rec_ecm.sid == r->sid) {
			memcpy(p + n, rec_ecm.pid, rec_ecm.n * sizeof(p[0]));
			n += rec_ecm.n;
		}
	}
	n += logo_pids(&c->tp, p + n);
	net_tuner_pids(p, n);
}

static void tune(void)
{
	is_tuned = !dvb_tune(&tuned, db_port_of(&tuned));
	tune_failed = no_signal = !is_tuned;
	tune_tried = tuned_at = ms();
	locked_at = 0;
}

void tv_zap(struct channel *c)
{
	if (!c)
		return;
	tv_epg_abort();
	tv_current = c;
	held = 0;
	softcam_off();
	close_filters();
	channel_pids(c, NULL, 0);
	if (!is_tuned || !tp_equal(&tuned, &c->tp)) {
		player_stop();
		tuned = c->tp;
		tune();
		nepg = 0;
		switch_told = 0;
	}
	f_pmt = dvb_filter_open(c->pmt, 0x02, 0xFF);
	pmt_since = ms();
	pat_tried = pmt_since - PAT_AGAIN;
	pmt_known = 0;
	f_eit = dvb_filter_open(0x12, 0x4E, 0xFF);
	if ((!clock_set || ms() - clock_at > CLOCK_AGE))
		f_tdt = dvb_filter_open(0x14, 0x70, 0xFF);
	db_sids(wanted);
	f_sch[0] = dvb_filter_open(0x12, 0x50, 0xF0);	/* the schedule: of this transport stream and of others */
	f_sch[1] = dvb_filter_open(0x12, 0x60, 0xF0);
	dvb_filter_buffer(f_sch[0], 65536);
	dvb_filter_buffer(f_sch[1], 65536);
	teletext(c);
	play();
}

void tv_seal(const struct channel *c)
{
	sealed = c;
}

int tv_is_sealed(const struct channel *c)
{
	return c && c == sealed;
}

void tv_replay(void)
{
	if (tv_current)
		play();
}

int tv_held(void)
{
	return held;
}

void tv_hold(int on)
{
	held = on;
	if (on)
		player_stop();
}

void tv_stop(void)
{
	softcam_off();
	player_stop();
}

void tv_retune_needed(void)
{
	tv_epg_abort();
	shift_abort();
	close_filters();
	/* their blocks are of the shared pool (mem.h): an internet stream wants them */
	ttx_reset("");
	ttx_of = 0;
	sub_reset(0);
	is_tuned = tune_failed = 0;
	held = 0;			/* what was paused is gone with the buffer */
	if (!rec_active())
		net_tuner_stop();
}

/* the clock from the satellite's TDT */
static void clock_tick(uint8_t *sec)
{
	int len;

	if (f_tdt && (len = dvb_filter_read(f_tdt, sec)) > 0) {
		time_t utc;

		if (si_tdt(sec, len, &utc)) {
#ifndef GFX_HOST
			struct timeval tv = { utc, 0 };
			time_t have = time(NULL);

			/* the network's time is the better one while it answers */
			if (!ui_ntp_fresh() && (have - utc > 2 || utc - have > 2))
				settimeofday(&tv, NULL);
#endif
			clock_set = 1;
			clock_at = ms();
			dvb_filter_close(f_tdt);
			f_tdt = NULL;
		}
	}
}

#define EPG_TPS 32
#ifndef EPG_DWELL
#define EPG_DWELL 30000		/* ms on one transponder */
#endif

#define LOGO_DWELL (25 * 60000)	/* where the logos are, while some are missing: two rounds; the rest another night */

static struct tp epg_tp[EPG_TPS];
static int epg_tps, epg_i = -1, logo_turn;
static uint32_t epg_since;

void tv_epg_abort(void)
{
	logo_turn = 0;
	if (epg_i >= 0) {
		epg_i = -1;
		close_filters();
	}
}

static void epg_tune(void)
{
	uint16_t logo[2];

	close_filters();
	net_tuner_pids(logo, logo_pids(&epg_tp[epg_i], logo));
	if (dvb_tune(&epg_tp[epg_i], db_port_of(&epg_tp[epg_i])))
		epg_since = ms() - (logo_turn ? LOGO_DWELL : EPG_DWELL);	/* on to the next */
	else
		epg_since = ms();
	f_sch[0] = dvb_filter_open(0x12, 0x40, 0xC0);	/* present / following and the schedule */
	if ((!clock_set || ms() - clock_at > CLOCK_AGE))
		f_tdt = dvb_filter_open(0x14, 0x70, 0xFF);
	dvb_filter_buffer(f_sch[0], 65536);
}

int tv_logo_turn(void)
{
	return logo_turn;
}

void tv_pids(void)
{
	if (tv_current && is_tuned && epg_i < 0)
		channel_pids(tv_current, NULL, 0);
}

const struct tp *tv_tuned(void)
{
	if (epg_i >= 0)
		return ms() - epg_since > 3000 ? &epg_tp[epg_i] : NULL;
	return tv_current && is_tuned && locked_at && !no_signal ? &tuned : NULL;
}

/* the transponders of the channel list, one after the other; 1: all done */
int tv_epg_step(void)
{
	static uint8_t sec[DVB_SECTION_MAX];
	uint16_t logo[2];
	int i, k;

	if (epg_i < 0) {
		struct channel *c;

		for (epg_tps = i = 0; (c = db_nth(LIST_ALL, i)); i++) {
			for (k = 0; k < epg_tps && !tp_equal(&epg_tp[k], &c->tp); k++)
				;
			if (k == epg_tps && epg_tps < EPG_TPS)
				epg_tp[epg_tps++] = c->tp;
		}
		if (!epg_tps)
			return 1;
		db_sids(wanted);
		is_tuned = 0;
		epg_i = 0;
		epg_tune();
		return 0;
	}
	schedule(f_sch[0], sec);
	clock_tick(sec);
	if (logo_turn && ms() - epg_since < LOGO_DWELL && logo_pids(&epg_tp[epg_i], logo))
		return 0;
	if (logo_turn) {
		tv_epg_abort();
		dvb_power_off();
		return 2;
	}
	if (ms() - epg_since < EPG_DWELL)
		return 0;
	if (++epg_i < epg_tps) {
		epg_tune();
		return 0;
	}
	for (k = 0; k < epg_tps; k++)
		if (logo_night(&epg_tp[k])) {
			ui_epg_save();
			logo_turn = 1;
			epg_i = k;
			epg_tune();
			return 0;
		}
	tv_epg_abort();
	dvb_power_off();
	return 1;
}

void tv_standby(void)
{
	int was_tuned = is_tuned;

	tv_stop();
	tv_retune_needed();
	if (rec_active())
		is_tuned = was_tuned;	/* the tuner stays: waking must not tune it anew under the recording */
	else
		dvb_power_off();
}

void tv_forget(struct channel *c)
{
	if (c == tv_current) {
		tv_stop();
		close_filters();
		tv_current = NULL;
	}
}

static struct epg *slot(uint16_t sid)
{
	int i;

	for (i = 0; i < nepg; i++)
		if (epg[i].sid == sid)
			return &epg[i];
	if (!epg && !(epg = mem_keep(EPG * sizeof(*epg))))
		return NULL;
	if (nepg == EPG)
		return NULL;
	memset(&epg[nepg], 0, sizeof(epg[0]));
	epg[nepg].sid = sid;
	return &epg[nepg++];
}

/* present and following of the tuned transponder as they are; elsewhere what the schedule store knows */
const struct si_event *tv_event(const struct channel *c, int following)
{
	static struct si_event e;
	time_t now = ui_time();
	int i;

	if (!c)
		return NULL;
	if (is_tuned && tp_equal(&tuned, &c->tp))
		for (i = 0; i < nepg; i++)
			if (epg[i].sid == c->sid && (epg[i].have >> following & 1) && epg[i].ev[following].start)
				return &epg[i].ev[following];
	if (!epg_at(c->tsid, c->sid, now, &e) || (!following && e.start > now))
		return NULL;
	if (following && e.start <= now && !epg_at(c->tsid, c->sid, e.start + e.dur, &e))
		return NULL;
	return &e;
}

/* the description of one programme in full: the lists keep its beginning only */
static struct { uint16_t tsid, sid; time_t start; char *text; size_t size; int got; } full;

void tv_full_text(const struct channel *c, time_t start, char *text, size_t size)
{
	full.text = c ? text : NULL;
	full.got = 0;
	if (c)
		full.tsid = c->tsid, full.sid = c->sid, full.start = start, full.size = size;
}

int tv_full_text_got(void)
{
	return full.got;
}

static void full_look(const uint8_t *sec, int len)
{
	if (full.text && !full.got && len >= 18 && (sec[3] << 8 | sec[4]) == full.sid && (sec[8] << 8 | sec[9]) == full.tsid)
		full.got = si_eit_text(sec, len, full.start, full.text, full.size);
}

/* a section once heard is not looked at again: its CRC names it */
static void schedule(struct dvb_filter *f, uint8_t *sec)
{
	static struct si_event ev;
	int i, len, at;

	uint32_t since = ms();

	/* a few milliseconds of a pass: what is not read now waits in the filter, or comes again */
	for (i = 0; i < 16 && ms() - since < 6 && (epg_hungry() || full.text) && (len = dvb_filter_read(f, sec)) > 0; i++) {
		uint32_t crc;
		uint16_t sid, tsid;

		if (len < 18)
			continue;
		full_look(sec, len);
		if (!epg_hungry())		/* read for the description only: it comes again */
			continue;
		sid = sec[3] << 8 | sec[4];
		tsid = sec[8] << 8 | sec[9];
		crc = (uint32_t)sec[len - 4] << 24 | sec[len - 3] << 16 | sec[len - 2] << 8 | sec[len - 1];
		if (!(wanted[sid >> 3] >> (sid & 7) & 1) || was_seen(crc))
			continue;
		for (at = 0; (at = si_eit_next(sec, len, at, &ev));)
			epg_put(tsid, sid, &ev, ui_time());
	}
}

uint32_t tv_event_serial(void)
{
	return serial;
}

int tv_no_signal(void)
{
	return no_signal;
}

static void pat_program(void *ctx, uint16_t sid, uint16_t pmt)
{
	struct channel *c = ctx;

	if (sid != c->sid || pmt == c->pmt)
		return;
	c->pmt = pmt;
	db_channels_changed();
	dvb_filter_close(f_pmt);
	f_pmt = dvb_filter_open(pmt, 0x02, 0xFF);
	pmt_since = ms();
}

int tv_ready(const struct channel *c)
{
	return c != tv_current || pmt_known;
}

/* the first PMT of the channel since it was tuned */
static void follow_pmt(uint8_t *sec)
{
	struct channel *c = tv_current;
	struct si_streams es;
	uint16_t sid, tsid;
	int len;

	if (f_pat && (len = dvb_filter_read(f_pat, sec)) > 0 && si_pat(sec, len, &tsid, pat_program, c)) {
		dvb_filter_close(f_pat);
		f_pat = NULL;
	}
	if (pmt_known)
		return;
	if (!f_pmt) {			/* it could not be opened */
		if (ms() - pmt_since > PMT_MISSING) {
			f_pmt = dvb_filter_open(c->pmt, 0x02, 0xFF);
			pmt_since = ms();
		}
		return;
	}
	len = dvb_filter_read(f_pmt, sec);
	/* not locked yet: it may be a rest of the transponder before, which has the same numbers */
	if (len > 0 && !locked_at)
		return;
	if (len <= 0 || !si_pmt(sec, len, &sid, &es) || sid != c->sid || (!es.vpid && !es.naudio)) {
		if (!f_pat && locked_at && ms() - pmt_since > PMT_MISSING && ms() - pat_tried > PAT_AGAIN) {
			pat_tried = ms();
			f_pat = dvb_filter_open(0, 0x00, 0xFF);
		}
		return;
	}
	dvb_filter_close(f_pmt);
	f_pmt = NULL;
	pmt_known = 1;
	c->es.scrambled = es.scrambled;		/* (the list has it in the flags) */
	if (memcmp(&c->es, &es, sizeof(es))) {
		c->es = es;
		db_channels_changed();
	}
	channel_pids(c, sec, len);
	if (!es.scrambled && c->flags & CH_SCRAMBLED) {		/* free by now */
		c->flags &= ~CH_SCRAMBLED;
		db_channels_changed();
	}
	softcam_watch(sec, len);
	teletext(c);
	if (es.vpid != playing_v || audio_pid(c) != playing_a)
		play();
}

void tv_tick(uint32_t now)
{
	softcam_tick(now);
	static uint8_t sec[DVB_SECTION_MAX];
	static uint32_t checked;
	int len, i, following;
	uint16_t sid;
	struct si_event ev;

	(void)now;
	player_poll();
	if (tv_current && tune_failed && ms() - tune_tried > 3000)
		tune();
	if (!tv_current || !is_tuned)
		return;
	for (i = 0; i < 6 && (len = dvb_filter_read(f_eit, sec)) > 0; i++) {
		full_look(sec, len);
		if (si_eit_pf(sec, len, &sid, &following, &ev)) {
			struct epg *e = slot(sid);

			epg_put(sec[8] << 8 | sec[9], sid, &ev, ui_time());

			if (e && (!(e->have >> following & 1) || e->ev[following].start != ev.start ||
				  strcmp(e->ev[following].title, ev.title))) {
				e->ev[following] = ev;
				e->have |= 1 << following;
				serial++;
			}
		}
	}
	subtitles();
	if (now - ui_key_at >= 1000) {	/* not while the menu moves: it takes tens of milliseconds */
		schedule(f_sch[0], sec);
		schedule(f_sch[1], sec);
	}
	follow_pmt(sec);
	{
		const uint8_t *pes;

		for (i = 0; i < 16 && (len = dvb_pes_read(f_ttx, &pes)) > 0; i++)
			ttx_pes(pes, len);
	}
	clock_tick(sec);
	if (ms() - checked > 500) {
		struct dvb_signal st;
		int lock = !dvb_status(&st) && st.lock;

		checked = ms();
		/* the signal came late (after a start the network is up only seconds later): the player has given up by now */
		if (lock && !locked_at && checked - played_at > 2500 && player_is_live() && !held && tv_current != sealed)
			play();
		/* the player ended and was started again: it knows of no channel */
		if (locked_at && player_lost() && checked - played_at > 1000 && tv_current)
			play();
		if (lock)
			locked_at = checked;
		no_signal = !lock && checked - (locked_at ? locked_at : tuned_at) > 2500;
		/* never locked: the switch may have missed its command (it was not powered yet).  Once */
		if (no_signal && !locked_at && !switch_told && checked - tuned_at > 8000 && !rec_active() && !shift_running()) {
			switch_told = 1;
			dvb_switch_again();
			tune();
			no_signal = 1;
		}
	}
}

/* what the tables read in the background need */
int tv_reserve(void)
{
	epg_reserve();
	epg = mem_keep(EPG * sizeof(*epg));
	wanted = mem_keep(8192);
	seen = mem_keep(SEEN * sizeof(*seen));
	return wanted && seen ? 0 : -1;
}
