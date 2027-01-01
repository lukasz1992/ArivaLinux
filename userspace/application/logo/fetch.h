/* fetch.h: the channels' logos from the stream the tuner is on into a directory.  lf_take() (mem.h) before, lf_give()
 * after. */
#ifndef LF_FETCH_H
#define LF_FETCH_H
/* until a full round has passed, *stop is set or the time is over; most: bytes of flash for all.  0: all that were
 * sent are there; else come again */
int lf_run(const char *dir, unsigned long most, int seconds, const volatile int *stop);

/* its parts, for the tests: begin, then ts_push() while lf_state() says LF_MORE */
enum { LF_MORE, LF_ROUND, LF_NOTHING };
int lf_begin(const char *dir, unsigned long most);
int lf_state(void);
int lf_end(int state);		/* how many pictures have no file; -1: no full round */
unsigned long lf_used(void);
#endif
