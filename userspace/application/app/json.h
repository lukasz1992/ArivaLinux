/* json.h: a streaming reader of JSON replies kept in a file: each scalar is reported with its path, like
 * "/data/[]/title"; the reply is never held whole */
#ifndef APPLICATION_JSON_H
#define APPLICATION_JSON_H

#define JSON_VAL	4096		/* a value, cut to fit (the address of a stream is the longest) */

enum { EV_BEGIN, EV_END, EV_VALUE };
typedef void (*json_fn)(void *ctx, int ev, const char *path, const char *val);
int json_walk(const char *file, json_fn on, void *ctx);	/* 0: not a whole JSON value */

#endif
