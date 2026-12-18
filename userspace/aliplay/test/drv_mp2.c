/* drv.c IN.mp1 OUT.s16 [DUAL_SECOND]: decode a Layer I/II stream frame by frame with mp2.h's API and write the
   stereo S16LE PCM (interleaved; mono duplicated, dual channel: programme 0 or 1 on both sides).
   Host build only.  Prints frames, bytes, sync skips, decode errors. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mp2.h"

int audio_dec_open(void);

int main(int argc, char **argv)
{
    if (audio_dec_open())
        return 2;
    if (argc < 3) {
        fprintf(stderr, "usage: %s IN.mp1 OUT.s16 [DUAL_SECOND]\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    u8 *in = malloc(n ? n : 1);
    if (fread(in, 1, n, f) != (size_t)n) { fprintf(stderr, "short read\n"); return 1; }
    fclose(f);
    mp2_dual_second = argc > 3 ? atoi(argv[3]) : 0;
    FILE *o = fopen(argv[2], "wb");
    if (!o) { perror(argv[2]); return 1; }
    mp2_reset();
    s16 *pcm = malloc(sizeof(s16) * 2 * 1152);
    long off = 0, frames = 0, skips = 0, errs = 0, samples = 0;
    while (off + 4 <= n) {
        struct mp2_header hd;
        if (!mp2_header(in + off, &hd)) { off++; skips++; continue; }
        if (off + (long)hd.bytes > n) break;                 /* truncated last frame */
        int r = mp2_decode(in + off, &hd, pcm);
        if (r != 0) errs++;
        fwrite(pcm, sizeof(s16), (size_t)hd.samples * 2, o);
        samples += hd.samples;
        off += hd.bytes;
        frames++;
    }
    fclose(o);
    fprintf(stderr, "frames %ld samples %ld bytes_left %ld skips %ld errors %ld\n", frames, samples, n - off,
            skips, errs);
    free(pcm);
    free(in);
    return errs ? 3 : 0;
}
