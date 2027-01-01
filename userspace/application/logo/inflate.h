/* inflate.h: RFC 1951 inflate with a 32 KiB window; output goes to a sink one byte at a time, so nothing is
 * buffered beyond the window.  The state is static: one stream at a time (PNG and the gzip carousel never overlap). */
#ifndef INFLATE_H
#define INFLATE_H
#include <stdint.h>
/* input: next byte, or -1 at the end of the input */
typedef int (*infl_src_fn)(void *ctx);
/* output: 0 = go on, -1 = stop (infl_* then returns -1) */
typedef int (*infl_sink_fn)(void *ctx, uint8_t b);
/* raw deflate stream: 0 after the last block, -1 on bad data, end of input or a refusing sink */
int infl_raw(infl_src_fn src, void *sctx, infl_sink_fn sink, void *kctx);
/* gzip member (RFC 1952): header checked and skipped, the deflate stream inflated, the trailer not read */
int infl_gzip(infl_src_fn src, void *sctx, infl_sink_fn sink, void *kctx);
#endif
