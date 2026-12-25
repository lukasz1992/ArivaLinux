/*
 * satipd.h - shared declarations of satipd: a small SAT>IP-style server (RTSP + HTTP + RTP/RTCP)
 * for one local DVB-S/S2 tuner.  Single-threaded epoll loop; no-MMU friendly (bulk memory = blk.c).
 */
#ifndef SATIPD_H
#define SATIPD_H

#include <stddef.h>
#include <stdint.h>

#define TS_PKT		188			/* MPEG-TS packet */
#define RTP_TS_PER_PKT	7			/* TS packets per RTP packet */
#define RTP_PAYLOAD	(RTP_TS_PER_PKT * TS_PKT)	/* 1316 */
#define RTP_PT		33			/* MPEG-2 TS payload type */
#define PID_ALL		8192			/* "all PIDs": one demux filter */
#define PID_COUNT	8193			/* 0..8192 */
#define MAX_PIDS	48			/* single PIDs at once: feeds / hardware filters of the demux (ali-dmx) */
#define BLK_SIZE	65536			/* every buffer block: at most 64 KiB */
#define PIDMAP_BYTES	1025			/* one bit per PID (0..8192) */
#define PM_GET(m, p)	(((m)[(p) >> 3] >> ((p) & 7)) & 1)
#define PM_SET(m, p)	((m)[(p) >> 3] |= (uint8_t)(1u << ((p) & 7)))

#define SESSION_TIMEOUT_S	5		/* announced in Session: ...;timeout= */
#define CHECK_PERIOD_MS		3000		/* liveness check period */
#define CHECK_MISSES_MAX	3		/* failed checks before the session is dropped */
#define RTCP_PERIOD_MS		200		/* SR/SDES/APP period (cfg.rtcp_ms) */
#define IDLE_CONN_MS		30000		/* connection without a session: closed after this */
#define SRC_MAX			64		/* satellites a request can name */
#define SRC_NONE		0xff		/* a src without a switch port */
#define TICK_MS			100		/* main timerfd period */
#define NCONN_MAX		16		/* simultaneous TCP connections */
#define SERVER_NAME		"satipd/1.0"

/* ---- log: 0 = error, 1 = warning, 2 = info (default), 3 = debug (-v, -vv) ---- */
enum { LOG_ERR = 0, LOG_WARN, LOG_INFO, LOG_DBG };
void logmsg(int lvl, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define LOGE(...) logmsg(LOG_ERR, __VA_ARGS__)
#define LOGW(...) logmsg(LOG_WARN, __VA_ARGS__)
#define LOGI(...) logmsg(LOG_INFO, __VA_ARGS__)
#define LOGD(...) logmsg(LOG_DBG, __VA_ARGS__)

uint64_t mono_ms(void);
uint64_t mono_us(void);
uint32_t rand32(void);
void rand_seed(void);				/* once at start (from /dev/urandom) */

/* ---- configuration (main.c) ---- */
struct config {
	int rtsp_port;				/* 554 */
	int http_port;				/* 8875 */
	const char *bind_ip;			/* "0.0.0.0" or one IPv4 address */
	int backend_fake;			/* 1 = fake backend */
	const char *fake_file;			/* fake backend: TS file (NULL = synthetic) */
	int adapter;				/* /dev/dvb/adapterN */
	int lnb_low;				/* MHz, 9750 */
	int lnb_high;				/* MHz, 10600; 0 = single LO */
	int lnb_switch;				/* MHz, 11700 */
	int diseqc;				/* 1 = DiSEqC 1.0 committed command + tone burst */
	uint8_t src_map[SRC_MAX];		/* DiSEqC 1.0 port (0..3) of src-1 or SRC_NONE, see -A */
	size_t buf_cap;				/* HTTP send queue cap in bytes (8 MiB; MEM_RESERVE may stop it earlier) */
	int rtcp_ms;				/* RTCP period */
	int verbose;
};
extern struct config cfg;

/* ---- tuning request: RF in kHz (Ku band); the backend converts it to IF ---- */
enum { SY_DVBS = 0, SY_DVBS2 = 1 };
enum { MT_QPSK = 0, MT_8PSK, MT_16APSK, MT_32APSK };
enum { PL_AUTO = 0, PL_OFF, PL_ON };
enum { FC_AUTO = 0, FC_12, FC_23, FC_34, FC_56, FC_78, FC_35, FC_45, FC_89, FC_910, FC_NONE };
enum { RO_35 = 0, RO_25, RO_20, RO_AUTO };

struct tune_req {
	uint32_t rf_khz;
	int pol_h;				/* 1 = horizontal/right (18 V), 0 = vertical/left (13 V) */
	int sys;				/* SY_DVBS / SY_DVBS2 */
	uint32_t sr_ksps;
	int mtype;				/* MT_* */
	int fec;				/* FEC_* */
	int ro;					/* RO_* */
	int plts;				/* PL_* */
	int src;				/* SAT>IP src 1..SRC_MAX: a satellite, cfg.src_map[src-1] its position */
	char pol_ch;				/* h v l r as received */
};

struct be_stats {
	int lock;				/* FE_HAS_LOCK */
	int level;				/* 0..255 */
	int quality;				/* 0..15 */
};

/* ---- backend (be_dvb.c = DVB API v5, be_fake.c = host tests) ---- */
struct be_ops {
	const char *name;
	int (*open)(int *poll_fd);		/* opens the devices; *poll_fd = fd to poll for TS */
	int (*tune)(const struct tune_req *r);
	int (*stats)(struct be_stats *s);
	int (*pid_set)(unsigned pid, int on);	/* one demux filter per PID (PID_ALL = all) */
	int (*read)(uint8_t *buf, size_t len);	/* bytes (multiple of 188), -1 with EAGAIN */
	void (*release)(void);			/* all filters off, LNB voltage and tone off */
};
extern const struct be_ops be_dvb_ops;
extern const struct be_ops be_fake_ops;
extern const struct be_ops *be;

/* ---- tuner.c: one tuner, PID reference counts over all streams ---- */
int tuner_init(void);				/* returns the fd to poll for TS, -1 on error */
int tuner_tune(const struct tune_req *r);
int tuner_is_tuned(void);
const struct tune_req *tuner_cur(void);
int tuner_stats(struct be_stats *s);
int tuner_pid_ref(unsigned pid, int on);
int tuner_pid_count(void);
void tuner_release(void);
void tuner_refresh_stats(void);

/* ---- blk.c: 64 KiB blocks from mmap (never malloc: musl's header would make 64 KiB into 128 KiB) ---- */
struct blk {
	uint8_t *mem;
	unsigned refs;
};
struct blk *blk_alloc(void);
void blk_ref(struct blk *b);
void blk_free(struct blk *b);			/* drops one reference */
unsigned blk_in_use(void);
#define MEM_RESERVE	(2u << 20)		/* 2 MiB of the Normal zone left to the rest of the system */
unsigned long mem_free(unsigned long *largest);	/* free bytes of the Normal zone, its largest block */

/* ---- params.c: SAT>IP URL parameters ---- */
int parse_src_map(const char *s, int adapter, uint8_t map[SRC_MAX]);
struct qparams {
	int have_tune;				/* freq= given */
	struct tune_req tr;
	int have_src, have_pol, have_msys, have_sr, have_mtype, have_fec, have_ro, have_plts;
	int pids_all, pids_none, pids_set;
	uint8_t pids_list[PIDMAP_BYTES];	/* bitmaps (PM_GET/PM_SET) */
	uint8_t addpids[PIDMAP_BYTES];
	uint8_t delpids[PIDMAP_BYTES];
	int have_addpids, have_delpids;
};
int params_parse(const char *query, struct qparams *q);	/* 0 ok, -1 bad */
void params_defaults(struct tune_req *r);
const char *pol_name(char c);
const char *sys_name(int s);
const char *mtype_name(int m);
const char *ro_name(int r);
const char *plts_name(int p);
const char *fec_name(int f);
int ses1_format(char *buf, size_t len, const struct tune_req *tr, const struct be_stats *st, int tuned, const char *pidstr);

/* ---- stream.c: PIDs wanted by one client; the RX pipeline (dvr0 -> blocks -> consumers) ---- */
struct stream {
	uint8_t want[PID_COUNT];		/* wanted by the client */
	uint8_t ref[PID_COUNT];			/* referenced in the tuner */
	int nwant;
	int active;				/* PLAY done */
};
void stream_init(struct stream *s);
int stream_set_pids(struct stream *s, const struct qparams *q);	/* -1: more than MAX_PIDS, nothing changed */
void stream_all(struct stream *s, int on);
void stream_start(struct stream *s);
void stream_stop(struct stream *s);
int stream_pidstr(const struct stream *s, char *buf, size_t len);
void rx_on_readable(void);
void rx_consumers_changed(void);
void rx_reset(void);
void rx_flush(void);				/* after a retune: throw away what is buffered */
extern uint64_t dvr_overflows;			/* the driver's DVR buffer overran (TS lost) */
extern uint64_t rx_nomem_bytes;		/* TS dropped because no block could be allocated */
uint64_t rx_total_bytes(void);

/* ---- rtp.c ---- */
struct rtp_out {
	int rtp_fd, rtcp_fd;			/* UDP, connected to the client */
	uint32_t ssrc;
	uint16_t seq;
	uint32_t pkts, octets;
	uint64_t next_rtcp_ms;
	uint64_t drops;				/* packets the socket did not take */
};
int rtp_open(struct rtp_out *o, const char *peer_ip, int cport_rtp, int cport_rtcp, int *sport_rtp, int *sport_rtcp, const char *bind_ip);
void rtp_close(struct rtp_out *o);
void rtp_send_block(struct rtp_out *o, struct blk *b, uint32_t off, uint32_t nbytes);
void rtp_rtcp_maybe(struct rtp_out *o, const char *ses1);
int rtp_read_rtcp(struct rtp_out *o);

#endif
