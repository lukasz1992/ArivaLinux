/* pvrd.h: what the recording engine (rec.c) and the control code (pvrd.c) share: the event queue.
 * Events are posted from any thread; the main loop writes them to the connections (ev_flush). */
#ifndef PVRD_PVRD_H
#define PVRD_PVRD_H

void ev_init(void);				/* main thread, once: the wake-up pipe */
int ev_fd(void);				/* read end of the wake-up pipe (poll) */
void ev_post(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void ev_wake(void);				/* any thread: wake the main loop without an event */
void ev_flush(void);				/* main thread: send the queued events */

#endif
