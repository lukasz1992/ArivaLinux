/* dec ES OUT.s16 : decode an AC-3 / E-AC-3 elementary stream with ac3.c (host build), stereo s16 LR out.
   Frames: ac3_header() scan; ac3_decode() returns 1 for E-AC-3 dependent/other substreams (skipped). */
#include <stdio.h>
#include <stdlib.h>
#include "ac3.h"

int audio_dec_open(void);

int main(int argc, char **argv)
{
    if (audio_dec_open())
        return 2;
    FILE *f, *o;
    long n, off = 0, nf = 0, err = 0, skip = 0, maxf = -1;
    unsigned char *buf;
    static s16 pcm[1536 * 2];

    if (argc < 3) return 2;
    if (argc > 3) maxf = atol(argv[3]);
    f = fopen(argv[1], "rb"); o = fopen(argv[2], "wb");
    if (!f || !o) return 2;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    buf = malloc(n + 16);
    if (!buf || fread(buf, 1, n, f) != (size_t)n) return 2;
    ac3_reset();
    while (off + 8 <= n && (maxf < 0 || nf < maxf)) {
        struct ac3_header hd;
        int r;
        if (!ac3_header(buf + off, n - off, &hd)) { off++; continue; }
        if (off + hd.bytes > n) break;
        r = ac3_decode(buf + off, &hd, pcm);
        if (r == 1) { skip++; off += hd.bytes; continue; }
        if (r) err++;
        fwrite(pcm, 2, (size_t)hd.samples * 2, o);
        nf++;
        off += hd.bytes;
    }
    fclose(o);
    fprintf(stderr, "frames %ld broken %ld skipped %ld\n", nf, err, skip);
    return 0;
}
