#ifndef ALIPLAY_DEMUX_TS_H
#define ALIPLAY_DEMUX_TS_H

#include <stdint.h>

uint16_t pid_of(const uint8_t *p);
int pusi(const uint8_t *p);
/* a PSI section being put together from its packets (psi_feed); zero it before the first packet */
struct psi {
	uint8_t buf[1024];		/* 3 + section_length (<= 1021) */
	unsigned int len, need, cc;
	int on;				/* collecting */
};

const uint8_t *body(const uint8_t *p, unsigned int *len);
int psi_feed(struct psi *s, const uint8_t *p);
void parse_pat(const uint8_t *s, unsigned int len);
void parse_pmt(const uint8_t *s, unsigned int len);
/* the programme of a file, looked for packet by packet; zero it before the first one */
struct psi_find {
	struct psi pat, pmt;		/* pmt.buf: the PMT found */
	uint16_t pid[64];		/* the PMTs the PAT names */
	uint8_t seen[64];		/* how often each has begun */
	int n;
};
int psi_find(struct psi_find *f, const uint8_t *p);	/* 1: streams[], pmt_pid and pcr_pid are known */
int type_of(uint16_t pid);
uint16_t pick(int audio);

#endif
