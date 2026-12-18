/* drv.c: host driver. drv adts|latm <stream> <out.s16> [meta.txt] : walks the stream with aac_sync / aac_decode,
   writes interleaved S16 stereo, one meta line per frame: offset bytes ret rate samples channels */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "aac.h"
#include "aac_int.h"

static s16 lr[AAC_MAX_SAMPLES * 2];

int audio_dec_open(void);

int main(int argc, char **argv)
{
    if (audio_dec_open())
        return 2;
    if (argc < 4) {
        fprintf(stderr, "usage: drv adts|latm stream out.s16 [meta]\n");
        return 2;
    }
    int latm = strcmp(argv[1], "latm") == 0;
    FILE *f = fopen(argv[2], "rb");
    if (!f)
        return 2;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    u8 *d = malloc(n + 16);
    if (fread(d, 1, n, f) != (size_t)n)
        return 2;
    fclose(f);
    memset(d + n, 0, 16);
    FILE *o = fopen(argv[3], "wb");
    FILE *m = argc > 4 ? fopen(argv[4], "w") : NULL;
    aac_reset();
    long off = 0;
    long frames = 0, nsync = 0, nerr = 0, nout = 0, nskip = 0;
    while (off < n) {
        struct aac_header hd;
        memset(&hd, 0, sizeof hd);
        hd.latm = latm;
        int s = aac_sync(d + off, (size_t)(n - off), latm, &hd);
        if (s != 1) {
            off++;
            continue;
        }
        nsync++;
        if (hd.bytes == 0 || off + hd.bytes > n) {
            nskip++;
            break;
        }
        /* copy into a buffer with 16 bytes slack so a broken frame cannot read beyond its own copy */
        u8 *fr = malloc(hd.bytes + 16);
        memcpy(fr, d + off, hd.bytes);
        memset(fr + hd.bytes, 0, 16);
        int r = aac_decode(fr, &hd, lr);
        if (r == 0 || r == -1) {
            if (hd.samples > AAC_MAX_SAMPLES) {
                fprintf(stderr, "samples %u too big at %ld\n", hd.samples, off);
                return 3;
            }
            if (o)
                fwrite(lr, 4, hd.samples, o);
            nout += hd.samples;
        }
        if (r == -1)
            nerr++;
        if (m)
            fprintf(m, "%ld %u %d %u %u %d\n", off, hd.bytes, r, hd.rate, hd.samples, hd.channels);
        free(fr);
        off += hd.bytes;
        frames++;
    }
    if (o)
        fclose(o);
    if (m)
        fclose(m);
    fprintf(stderr, "ps_used %d ", aac_sbr_ps_used);
    fprintf(stderr, "frames %ld sync %ld broken %ld skipped %ld out_samples %ld\n", frames, nsync, nerr, nskip, nout);
    free(d);
    return 0;
}
