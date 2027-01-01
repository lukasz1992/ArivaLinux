/* dvb.h: the tuner, section filters, PSI/SI and channel scan */
#ifndef APPLICATION_DVB_H
#define APPLICATION_DVB_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* ---- transponder --------------------------------------------------------------------------------------------- */
struct tp {
	uint8_t sat;		/* index of the satellite */
	uint8_t pol_h, s2, mod, fec;	/* mod: 0 QPSK, 1 8PSK, 2 16APSK; fec: index of dvb_fec_name, 0 auto */
	uint32_t khz, ksym;
};
/* field by field: the padding of the structure is not defined */
static inline int tp_equal(const struct tp *a, const struct tp *b)
{
	return a->sat == b->sat && a->pol_h == b->pol_h && a->s2 == b->s2 && a->mod == b->mod && a->fec == b->fec &&
	       a->khz == b->khz && a->ksym == b->ksym;
}
extern const char *const dvb_fec_name[8];
extern const char *const dvb_mod_name[3];

/* the LNB: the universal one, the only kind supported */
#define LNB_LOW		9750000		/* kHz: of its oscillators */
#define LNB_HIGH	10600000
#define LNB_SWITCH	11700000	/* from here on the high one */

/* ---- frontend (fe.c: the receiver; fe_file.c: the PC, transport stream files) --------------------------------- */
struct dvb_signal { int lock; int strength, quality; int dbm10, cnr10; uint32_t errors; int lock_only; };	/* 0..1000; 1/10; lock_only: no levels known */

int dvb_tune(const struct tp *tp, int diseqc_port);	/* port: -1 none, 0..3 */
void dvb_switch_again(void);	/* the next dvb_tune() tells the DiSEqC switch, also what it was told before */
int dvb_status(struct dvb_signal *st);
void dvb_power_off(void);	/* LNB supply off */

/* a virtual tuner in place of the box's own: a SAT>IP server's streams over HTTP (fe_net.c); ip 0: none */
void net_tuner_set(uint32_t ip, uint16_t port);
void net_tuner_pids(const uint16_t *pid, int n);	/* those a channel or a scan will need: one stream with them all */
void net_tuner_stop(void);				/* the demux is wanted for a file */

#define DVB_SECTION_MAX 4096
/* sections of one PID whose table_id matches (table & mask), CRC checked; NULL: no filter */
struct dvb_filter;
struct dvb_filter *dvb_filter_open(uint16_t pid, uint8_t table, uint8_t mask);
int dvb_filter_read(struct dvb_filter *f, uint8_t *buf);	/* length of the next section, 0: none yet */
void dvb_filter_close(struct dvb_filter *f);
void dvb_filter_buffer(struct dvb_filter *f, int size);	/* room for bursts of sections */
/* the PES packets of one PID (teletext, subtitles) */
struct dvb_filter *dvb_pes_open(uint16_t pid);
int dvb_stc(struct dvb_filter *f, uint64_t *stc);		/* the programme clock, 90 kHz; -1: unknown */
int dvb_pes_read(struct dvb_filter *f, const uint8_t **pes);	/* length of the next whole packet, 0: none yet */

/* cuts a byte stream of PES packets (the demux's TAP output) */
#define PES_MAX 65542
struct pes_cut { uint8_t *buf; int len, done; };
void pes_put(struct pes_cut *c, const uint8_t *data, int n);	/* n <= room */
int pes_room(const struct pes_cut *c);
int pes_next(struct pes_cut *c, const uint8_t **pes);		/* valid until the next call */

/* ---- text ---------------------------------------------------------------------------------------------------- */
char *dvb_text_lang(const uint8_t *src, size_t len, const uint8_t *lang, char *dst, size_t dstlen);
void iso_lang(char dst[4], const uint8_t *src);

/* ---- tables -------------------------------------------------------------------------------------------------- */
#define SI_AUDIO 8
#define SI_SUBS 8

struct si_track { uint16_t pid; uint8_t type, kind; char lang[4]; uint16_t page; };
/* audio kind: 0 MPEG, 1 AAC, 2 AC-3, 3 E-AC-3, 4 DTS; subtitle kind: 0 DVB, 1 teletext; page: DVB composition page or
 * the teletext page */
struct si_streams {
	uint16_t pcr, vpid, txt_pid;
	uint8_t vtype, scrambled;
	uint8_t naudio, nsubs;
	struct si_track audio[SI_AUDIO], subs[SI_SUBS];
};
struct si_event { time_t start; uint32_t dur; char title[96], text[512]; };

/* each returns 0 if the section is not what it should be */
int si_pat(const uint8_t *s, int len, uint16_t *tsid, void (*program)(void *c, uint16_t sid, uint16_t pmt), void *c);
int si_pmt(const uint8_t *s, int len, uint16_t *sid, struct si_streams *out);
int si_sdt(const uint8_t *s, int len, uint16_t *onid,
	   void (*service)(void *c, uint16_t sid, int type, int scrambled, const char *name, const char *provider),
	   void *c);
int si_eit_pf(const uint8_t *s, int len, uint16_t *sid, int *following, struct si_event *ev);
/* the events of any EIT section: at = 0 for the first, returns the place of the next, 0 when there is none */
int si_eit_next(const uint8_t *s, int len, int at, struct si_event *ev);
int si_eit_text(const uint8_t *s, int len, time_t start, char *text, size_t size);	/* of the event that starts then */
int si_tdt(const uint8_t *s, int len, time_t *utc);
/* the ca_pmt object (EN 50221) of a PMT section, for a CAM or a softcam; its length, 0: no CA descriptors in it */
int si_ca_pids(const uint8_t *s, int len, uint16_t *pid, int max);	/* the ECM PIDs of a PMT section; how many */
int si_ca_pmt(const uint8_t *s, int len, uint8_t *out, int max);

/* ---- scan ---------------------------------------------------------------------------------------------------- */
struct scan_service {
	uint16_t onid, tsid, sid, pmt;
	uint8_t type, scrambled, has_pmt;
	char name[64], provider[32];
	struct si_streams es;
};
struct scan_status {
	int done, total;		/* transponders */
	int lock;
	const struct tp *tp;		/* the one being looked at */
	int tv, radio;
};
/* an operator's channel numbers, read on the first transponders of a scan: descriptor `tag` of the NIT (table 0x40),
 * the BAT (0x4a) or the FastScan network table (0xbc), for the network / bouquet ids given (none: any) */
struct scan_rule {
	uint16_t pid;
	uint8_t table, tag, nids;
	uint16_t ids[8];
	void (*number)(uint16_t onid, uint16_t tsid, uint16_t sid, uint16_t lcn);
};
void scan_numbers(const struct scan_rule *rule);	/* for the scan_start() that follows; NULL: none */
void scan_start(const struct tp *tps, int n, int (*port_of)(const struct tp *),
		void (*found)(const struct tp *tp, const struct scan_service *s));
int scan_step(struct scan_status *st);		/* 0 when finished */
void scan_stop(void);

int scan_reserve(void);		/* memory, at start; -1: none */
void dvb_reserve(void);

#endif
