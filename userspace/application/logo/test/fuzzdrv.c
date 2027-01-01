/* fuzzdrv: test driver (not built into the box).  fuzzdrv MODE FILE...: each file is fed to one parser, in one
 * process; the name is printed to stderr before each, so a crash names its input.  Build with ASan/UBSan and -DLF_TEST.
 * MODE: png (picture), lg (.lg decoder, both sizes), mod (DSM-CC module: BIOP -> gzip -> tar -> database), gz (gzip
 * stream -> tar -> database), ts (TS bytes: pictures and carousel sections). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "carousel.h"
#include "lgdec.h"
#include "lgenc.h"
#include "map.h"
#include "png.h"
#include "mem.h"
#include "ts.h"
#include "logopal.h"

int carousel_test_gz(const uint8_t *p, size_t n);
int carousel_test_module(const uint8_t *p, size_t n);

static uint8_t c160[160 * 120], c80[80 * 60], out[LG_FILE_MAX], frame[160 * 120];
static size_t outlen;

static void on_pes(const uint8_t *p, size_t n)
{
	size_t i; long off = -1; int plated[2];
	for (i = 0; i + 8 <= n; i++) if (p[i] == 137 && !memcmp(p + i, "\x89PNG\r\n\x1a\n", 8)) { off = (long)i; break; }
	if (off < 0) return;
	if (png_logo(p + off, n - (size_t)off, c160, c80)) return;
	if (lg_prepare(c160, c80, plated)) return;
	(void)lg_build(c160, c80, 1, out, &outlen);
	(void)lg_build(c160, c80, 0, out, &outlen);
	if (lg_decode(out, (int)outlen, 1, frame, 80) > 2) return;
}

static void on_sec(const uint8_t *s, size_t n) { carousel_section(s, n); }

int main(int argc, char **argv)
{
	int i, ok = 0, mode;
	if (argc < 3) return 2;
	mode = !strcmp(argv[1], "png") ? 0 : !strcmp(argv[1], "lg") ? 1 : !strcmp(argv[1], "mod") ? 2 :
	       !strcmp(argv[1], "gz") ? 3 : !strcmp(argv[1], "ts") ? 4 : !strcmp(argv[1], "sum") ? 5 : -1;
	if (mode < 0) return 2;
	if (mode == 5) {
		int i2;
		for (i2 = 2; i2 < argc; i2++) {
			FILE *f = fopen(argv[i2], "rb"); uint8_t *b = malloc(1 << 16); size_t n = f ? fread(b, 1, 1 << 16, f) : 0;
			if (f) fclose(f);
			if (b && n) { int s; unsigned long h[2] = { 2166136261u, 2166136261u }; int j;
				for (s = 0; s < 2; s++) { int fw = s ? 80 : 160, fh = s ? 60 : 120; memset(frame, 0, sizeof frame);
					if (lg_decode(b, (int)n, s, frame, fw) == 1) ok++;
					for (j = 0; j < fw * fh; j++) { h[s] ^= frame[j]; h[s] *= 16777619u; } }
				printf("%s %08lx %08lx\n", strrchr(argv[i2], '/') ? strrchr(argv[i2], '/') + 1 : argv[i2], h[0], h[1]); }
			free(b);
		}
		return 0;
	}
	if (lf_take()) return 2;
	ts_init(on_pes, on_sec);
	for (i = 2; i < argc; i++) {
		FILE *f = fopen(argv[i], "rb");
		size_t n, cap = 1 << 20; uint8_t *b;
		if (!f) continue;
		b = malloc(cap); n = b ? fread(b, 1, cap, f) : 0; fclose(f);
		fprintf(stderr, "%s\n", argv[i]);
		if (!b) continue;
		if (mode == 0) { if (!png_logo(b, n, c160, c80)) ok++; }
		else if (mode == 1) {
			int s;
			for (s = 0; s < 2; s++) if (lg_decode(b, (int)n, s, frame, s ? 80 : 160) == 1) ok++;
		}
		else if (mode == 2) { map_clear(); if (!carousel_test_module(b, n)) ok++; }
		else if (mode == 3) { map_clear(); if (!carousel_test_gz(b, n)) ok++; }
		else if (mode == 4) { map_clear(); ts_push(b, n); ts_flush(); if (map_ready) ok++; }
		else {
			/* sum: a hash of both frames of a .lg file, to compare with the Python decoder */
			int s; unsigned long h[2] = { 2166136261u, 2166136261u }; int j, k;
			for (s = 0; s < 2; s++) {
				int fw = s ? 80 : 160, fh = s ? 60 : 120;
				memset(frame, 0, sizeof frame);
				if (lg_decode(b, (int)n, s, frame, fw) == 1) ok++;
				for (j = 0; j < fw * fh; j++) { h[s] ^= frame[j]; h[s] *= 16777619u; }
				for (k = 0; k < 1; k++) (void)k;
			}
			printf("%s %08lx %08lx\n", argv[i], h[0], h[1]);
		}
		free(b);
	}
	printf("fuzzdrv %s: %d inputs, %d accepted\n", argv[1], argc - 2, ok);
	return 0;
}
