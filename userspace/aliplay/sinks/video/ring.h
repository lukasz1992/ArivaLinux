/*
 * ring.h: the decoders' stream source in ring mode.  The demux (ali-dmx decoder feed) copies the video PES payload
 * with the SGDMA into the VBV ring of /dev/alive; the parsers read it in place through the shared window `es`, whose
 * byte i is the ring byte i (no copy).  Every AU is contiguous in the ring; when the producer starts over at offset 0
 * it publishes the gap as a PAD record, which closes the current "segment".  A parser reaching the end of a closed
 * segment calls ring_jump() and continues at the new segment's first byte.
 */
#ifndef M2V_RING_H
#define M2V_RING_H

#include <stddef.h>
#include <stdint.h>

extern int es_ring;		/* ring mode on (ring_attach) */
extern int es_seg_closed;	/* the bytes up to es_len are all there will be in this segment */
extern volatile int ring_input_done;	/* set by the feeder: no more data will come (end of file) */

/* after ALI_VE_IOCALLOC: attach as the consumer, map the rings, es = the VBV ring; -ENOMEM if the AU mirror is not
   allocated */
int ring_attach(int fd);
/* free the AU mirror (after the source is done) */
void ring_detach(void);
/* give back everything before `keep` (offset in the current segment), take the AUs that arrived */
void ring_release(size_t keep);
/* wait until something new arrived (AU, end of segment) or the input ended (es_eof set); 0 or -1 on error */
int ring_wait(void);
/* the parser reached the end of a closed segment: *at = the next segment's first byte; -1 at the end of the input */
int ring_jump(size_t *at);
/* pts of the AU holding byte `off` of the current segment: 1 and *pts, 0 if that AU has none */
int ring_pts(size_t off, uint64_t *pts);
/* the same, and *id names the AU record: a record covers several pictures when a PES holds more than one, and its pts
   belongs to the first of them */
int ring_pts_au(size_t off, uint64_t *pts, uint64_t *id);
/* free bytes of the VBV ring (for the feeder's pacing) */
uint32_t ring_free(void);
uint32_t ring_size(void);
/* the producer's side, without the demux: room for up to need bytes in one piece (waits; NULL on a stop), then what was
   written there as one access unit */
uint8_t *ring_reserve(size_t need, uint32_t *off);
int ring_publish(uint32_t off, size_t len, uint64_t pts);
/* the ring's record counts (ALI_VE_IOCRING): AU records, SC records */
void ring_records(uint32_t *au, uint32_t *sc);

#endif
