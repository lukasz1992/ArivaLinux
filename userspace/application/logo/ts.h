/* ts.h: transport stream input.  Packets of the two PIDs we use are assembled here: PES of the picture PID (one
 * callback per PES packet) and private sections of the carousel PID (one callback per complete, CRC-good section).
 * In production the kernel delivers the section PID already split and the PES PID as TS packets; the file mode
 * (-f) feeds TS packets, and both go through the same handlers. */
#ifndef TS_H
#define TS_H
#include <stddef.h>
#include <stdint.h>
extern int ts_pid_pics, ts_pid_sec;	/* defaults 4155 and 4160; -p changes them before ts_init */
#define TS_PES_MAX 24576	/* a picture PES is about 22 KB (the PNG is at most that); longer ones are dropped */
#define TS_SEC_MAX 4096		/* a private section: 3 + section_length <= 4096 */
typedef void (*ts_pes_fn)(const uint8_t *pes, size_t n);
typedef void (*ts_sec_fn)(const uint8_t *sec, size_t n);
void ts_init(ts_pes_fn on_pes, ts_sec_fn on_sec);
/* any bytes of a TS stream (resynchronised on 0x47); whole packets are processed as they complete */
void ts_push(const uint8_t *b, size_t n);
/* one whole 188-byte packet */
void ts_packet(const uint8_t *p);
/* a section that the kernel already checked (DMX_CHECK_CRC) or ts_packet checked: delivered as is */
void ts_section_direct(const uint8_t *sec, size_t n);
/* end of input: the PES still being built is delivered */
void ts_flush(void);
#endif
