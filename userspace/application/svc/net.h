/* net.h: what comes from the network, by way of userspace/fetch, compiled in: one thread for each thing wanted.  Nothing here
 * waits; fetch_poll() is called from the main loop. */
#ifndef APPLICATION_NET_H
#define APPLICATION_NET_H

struct fetch {
	int max_height;		/* HLS variant to pick, 0: 720 lines; kept from one request to the next */
	int start_s;		/* the next stream: a fragmented film from this second (0: the start); used by fetch_stream */
	int from_ms;		/* the stream that runs: where its film begins, as fetch says (0: the start) */
	int seekable;		/* the stream that runs is a complete film in two parts: fetch can start it anywhere */
	struct fetch_job *job;	/* NULL: not running */
	int errfd;		/* fetch's messages */
	int datafd;		/* a stream: the data, for the player; -1: none */
	int datafd2;		/* its sound, when the type is "fmp4a"; -1: none */
	int len;
	char buf[512];
	char type[8], title[256], err[96];
	int buffering, done, status;	/* done: it has ended, status: its exit status */
};
#define FETCH_INIT { .errfd = -1, .datafd = -1, .datafd2 = -1 }

int fetch_stream(struct fetch *f, const char *url);	/* 0: started; else done and status are set */
int fetch_get(struct fetch *f, const char *url, const char *post, const char *file);	/* the body into file */
int fetch_poll(struct fetch *f);			/* 1: something has changed */
void fetch_kill(struct fetch *f);

#endif
