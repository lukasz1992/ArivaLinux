/* mp3test.c: host test of decoders/mp3.c.
     mp3test dec  in.mp3 out.pcm        decode all frames to s16le stereo
     mp3test cmp  in.mp3 ref.pcm        decode, align with ref (offset 0..2200), SNR and max error
     mp3test fuzz in.mp3 iters seed     garbage frames and truncated frames (run under ASan/UBSan)
     mp3test time in.mp3 reps           decode time
   The frames are walked here: an ID3v2 tag is skipped; a Xing/Info/VBRI frame is not decoded (ffmpeg drops it too).
   Test-side arithmetic uses doubles only for the printed SNR. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include "mp3.h"
#include "audio_state.h"

static struct mp3_state mstate;     /* the decoder state (audio_dec.c allocates it the same way) */

static u8 *load(const char *path, long *len)
{
    FILE *f = fopen(path, "rb");
    u8 *b;

    if (!f) {
        perror(path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)*len + 8);
    if (fread(b, 1, (size_t)*len, f) != (size_t)*len)
        exit(2);
    fclose(f);
    return b;
}

static long id3_skip(const u8 *b, long n)
{
    if (n >= 10 && !memcmp(b, "ID3", 3)) {
        long s = ((long)(b[6] & 0x7f) << 21) | ((long)(b[7] & 0x7f) << 14) | ((long)(b[8] & 0x7f) << 7) | (b[9] & 0x7f);
        return 10 + s + ((b[5] & 0x10) ? 10 : 0);
    }
    return 0;
}

/* a frame at p: the header is valid and the next frame (if any) starts where this one ends */
static int frame_at(const u8 *b, long n, long p, struct mp3_header *hd)
{
    if (p + 4 > n || !mp3_header(b + p, hd))
        return 0;
    if (p + (long)hd->bytes > n)
        return 0;
    if (p + (long)hd->bytes + 4 <= n && !mp3_header(b + p + hd->bytes, hd))
        return 0;
    return mp3_header(b + p, hd);
}

static int is_info_frame(const u8 *f, const struct mp3_header *hd)
{
    int mpeg1 = hd->version == 1, mono = hd->channels == 1;
    int side = mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17);
    int crc = !(f[1] & 1), o = 4 + side + (crc ? 2 : 0);

    return !memcmp(f + o, "Xing", 4) || !memcmp(f + o, "Info", 4) || !memcmp(f + 36, "VBRI", 4);
}

/* decode the file into a malloc'd s16 stereo array; returns the frame count */
static long decode_file(const u8 *b, long n, s16 **outp, long *samplesp, int verbose)
{
    long p = id3_skip(b, n), cap = 1 << 20, ns = 0, frames = 0, bad = 0;
    s16 *out = malloc(cap * 2 * sizeof(s16));

    while (p < n) {
        struct mp3_header hd;
        int got;

        if (!frame_at(b, n, p, &hd)) {
            p++;
            continue;
        }
        if (!is_info_frame(b + p, &hd)) {
            if (ns + hd.samples > cap) {
                cap *= 2;
                out = realloc(out, cap * 2 * sizeof(s16));
            }
            got = mp3_decode(b + p, &hd, out + ns * 2);
            if (got)
                bad++;
            ns += hd.samples;
            frames++;
        }
        p += hd.bytes;
    }
    if (verbose)
        fprintf(stderr, "frames %ld (broken %ld), samples %ld\n", frames, bad, ns);
    *outp = out;
    *samplesp = ns;
    return frames;
}

static int cmp(const char *in, const char *refname)
{
    long n, rn, ns, nch = 2, best_off = -1, i, off, ncmp, count, nref;
    u8 *b = load(in, &n);
    u8 *rb = load(refname, &rn);
    s16 *out, *mono = NULL, *o;
    const s16 *ref = (const s16 *)rb;
    double sig = 0, noise = 0, snr;
    long maxd = 0, bestcost = -1;
    struct mp3_header hd;
    long p = id3_skip(b, n);

    while (p < n && !frame_at(b, n, p, &hd))
        p++;
    if (p < n)
        nch = hd.channels;
    decode_file(b, n, &out, &ns, 1);
    if (nch == 1) {                       /* the reference is mono: compare the left side (both sides are equal) */
        mono = malloc(ns * sizeof(s16));
        for (i = 0; i < ns; i++)
            mono[i] = out[2 * i];
        o = mono;
    } else {
        o = out;
    }
    nref = rn / (2 * nch);
    ncmp = ns < nref ? ns : nref;
    if (ncmp > 65536)
        ncmp = 65536;
    /* the offset (ours delayed by the encoder's delay): the best match on the first samples */
    for (off = 0; off <= 2200 && off + ncmp <= ns; off++) {
        long cost = 0;

        for (i = 0; i < ncmp * nch; i++) {
            long d = o[i + off * nch] - ref[i];

            cost += d < 0 ? -d : d;
        }
        if (bestcost < 0 || cost < bestcost) {
            bestcost = cost;
            best_off = off;
        }
    }
    if (best_off < 0) {
        printf("%-28s no reference samples\n", in);
        return 0;
    }
    count = ns - best_off < nref ? ns - best_off : nref;
    for (i = 0; i < count * nch; i++) {
        long d = o[i + best_off * nch] - ref[i];
        long a = d < 0 ? -d : d;

        if (a > maxd)
            maxd = a;
        sig += (double)ref[i] * ref[i];
        noise += (double)d * d;
    }
    snr = noise > 0 ? 10 * log10(sig / noise) : 999.0;
    printf("%-22s %s offset %5ld  samples %8ld  max|err| %3ld  SNR %7.2f dB  %s\n", in, nch == 1 ? "mono" : "stereo",
           best_off, count, maxd, snr, snr >= 75.0 ? "PASS" : "FAIL");
    free(out);
    free(mono);
    free(b);
    free(rb);
    return snr >= 75.0;
}

static unsigned rnd_state = 1;
static unsigned rnd(void)
{
    rnd_state = rnd_state * 1103515245u + 12345u;
    return (rnd_state >> 8) & 0xffffff;
}

/* the fuzz: real frames with random bytes changed (side info, main data, header), truncated frames, and frames
   with a random header; the decoder state runs on through them (the reservoir too), exact-size buffers so that
   ASan sees any read past the frame */
static int fuzz(const char *in, long iters, unsigned seed)
{
    long n, i, nfr = 0, ok = 0, broken = 0, cnt = 0;
    u8 *b = load(in, &n);
    long *offs = malloc(sizeof(long) * 100000);
    long p = id3_skip(b, n);

    rnd_state = seed;
    mp3_reset();
    while (p < n && nfr < 100000) {
        struct mp3_header hd;

        if (!frame_at(b, n, p, &hd)) {
            p++;
            continue;
        }
        offs[nfr++] = p;
        p += hd.bytes;
    }
    for (i = 0; i < iters; i++) {
        struct mp3_header hd, src;
        long f = nfr ? (long)(rnd() % nfr) : 0, j, nmut, side, mode = i % 4;
        u8 *fr, *fr2;
        s16 *o = malloc(2304 * sizeof(s16));
        int r = 0;

        if (!nfr)
            break;
        if (i % 8 == 7) {                    /* random bytes, random length, a random header */
            long len = 1 + (long)(rnd() % 1500);
            u8 *rb = calloc(len + 8, 1);   /* mp3_header() reads 4 bytes: keep them in the buffer */
            long q;

            for (q = 0; q < len; q++)
                rb[q] = (u8)rnd();
            if (rnd() & 1) {
                rb[0] = 0xff;
                rb[1] = 0xe0 | (u8)(rnd() & 0x1f);
            }
            if (!mp3_header(rb, &hd)) {
                hd.bytes = (u32)len;
                hd.samples = 1152;
            }
            if (hd.bytes > (u32)len)
                hd.bytes = (u32)len;     /* the buffer is all there is */
            r = mp3_decode(rb, &hd, o);
            if (r == 0)
                ok++;
            else
                broken++;
            cnt++;
            free(rb);
            free(o);
            continue;
        }
        mp3_header(b + offs[f], &src);
        hd = src;
        side = src.version == 1 ? (src.channels == 1 ? 17 : 32) : (src.channels == 1 ? 9 : 17);
        fr = malloc(src.bytes + 8);
        memcpy(fr, b + offs[f], src.bytes);
        memset(fr + src.bytes, 0, 8);
        if (mode == 0) {                     /* a few bytes of the main data changed */
            nmut = 1 + rnd() % 8;
            for (j = 0; j < nmut; j++)
                fr[4 + side + rnd() % (src.bytes - 4 - side)] = (u8)rnd();
        } else if (mode == 1) {              /* the side information */
            for (j = 0; j < side; j++)
                fr[4 + j] = (u8)rnd();
        } else if (mode == 2) {              /* the main data all random */
            for (j = 4 + side; j < (long)src.bytes; j++)
                fr[j] = (u8)rnd();
        } else {                             /* truncated: the decoder must refuse without reading past it */
            hd.bytes = (u32)(rnd() % src.bytes);
        }
        fr2 = malloc(hd.bytes > 0 ? hd.bytes : 1);
        memcpy(fr2, fr, hd.bytes);
        r = mp3_decode(fr2, &hd, o);
        if (r == 0)
            ok++;
        else
            broken++;
        cnt++;
        free(fr2);
        free(fr);
        free(o);
    }
    printf("fuzz %s: %ld decodes (%ld frames in the file): ok %ld, broken %ld\n", in, cnt, nfr, ok, broken);
    free(offs);
    free(b);
    return 0;
}

static int timing(const char *in, int reps)
{
    long n, ns, r;
    u8 *b = load(in, &n);
    s16 *out;
    clock_t c0, c1;
    double secs;

    c0 = clock();
    for (r = 0; r < reps; r++) {
        mp3_reset();
        decode_file(b, n, &out, &ns, 0);
        free(out);
    }
    c1 = clock();
    secs = (double)(c1 - c0) / CLOCKS_PER_SEC / reps;
    printf("%s: %ld samples (%.1f s of audio) decoded in %.3f s (host)\n", in, ns, (double)ns / 44100.0, secs);
    free(b);
    return 0;
}

int main(int argc, char **argv)
{
    mp3_attach(&mstate);
    if (argc >= 4 && !strcmp(argv[1], "dec")) {
        long n, ns;
        u8 *b = load(argv[2], &n);
        s16 *out;
        FILE *f;

        mp3_reset();
        decode_file(b, n, &out, &ns, 1);
        f = fopen(argv[3], "wb");
        fwrite(out, 4, (size_t)ns, f);
        fclose(f);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "cmp"))
        return cmp(argv[2], argv[3]) ? 0 : 1;
    if (argc >= 5 && !strcmp(argv[1], "fuzz"))
        return fuzz(argv[2], atol(argv[3]), (unsigned)atol(argv[4]));
    if (argc >= 4 && !strcmp(argv[1], "time"))
        return timing(argv[2], atoi(argv[3]));
    fprintf(stderr, "usage: mp3test dec|cmp|fuzz|time ...\n");
    return 2;
}
