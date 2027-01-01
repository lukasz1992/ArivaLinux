/*
 * fetchlib.h: fetch (fetch.c) as threads of the caller: no process is started
 * for a request. SIGPIPE must be ignored.
 */
#ifndef FETCHLIB_H
#define FETCHLIB_H

struct fetch_job;


/*
 * out2 (-1: none) takes the sound of a stream that comes in two parts ("type fmp4a": fragmented MP4, the picture to
 * out and the sound to out2, both to be read at once); it is the job's as the others are.
 *
 * The body (or the stream) goes to out, the messages of fetch.c's header comment
 * to err, followed by "exit N" (the program's exit status); both descriptors are
 * closed when the request has ended, and are the job's from the call on, also
 * when it fails (NULL).
 */
/* start_s: a fragmented MP4 film in two parts starts at this second (0: the beginning); the owner is told "start MS" */
struct fetch_job *fetch_job_start(const char *url, const char *post, int streaming, int max_height, int start_s,
				  int out, int out2, int err);
/* the caller is done with it: one still running is stopped, without waiting */
void fetch_job_drop(struct fetch_job *j);

#endif
