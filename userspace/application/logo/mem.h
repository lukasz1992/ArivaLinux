/* mem.h: where the buffers and tables are: in three blocks of the application's pool (app/mem.h), taken for a run and
 * given back after it.  The tests have a guard after each of them, which the sanitizer watches. */
#ifndef LF_MEM_H
#define LF_MEM_H
#include <stdint.h>
#ifdef LF_TEST
#define LF_GAP		64
#define LF_BLOCK	(65536 + 1024)
#else
#define LF_GAP		0
#define LF_BLOCK	65536
#endif
#define LF_AFTER(at, size) ((at) + (size) + LF_GAP)
#define MOD_MAX		61440u		/* the module with the channels: 53.7 KB; a bigger one is not read */
enum {
	A_WINDOW = 0,				/* inflate.c */
	A_PES = LF_AFTER(A_WINDOW, 32768),	/* ts.c */
	A_TAR = LF_AFTER(A_PES, 24576),		/* carousel.c */
	A_CRC = LF_AFTER(A_TAR, 4800),		/* ts.c */
	A_END = LF_AFTER(A_CRC, 1024),
	B_FILE = 0,				/* fetch.c */
	B_LARGE = LF_AFTER(B_FILE, 24024),
	B_SMALL = LF_AFTER(B_LARGE, 160 * 120),
	B_MAP = LF_AFTER(B_SMALL, 80 * 60),	/* map.c */
	B_PNG = LF_AFTER(B_MAP, 10240),		/* png.c */
	B_END = LF_AFTER(B_PNG, 5600),
	C_MODULE = 0,				/* carousel.c */
	C_SECTION = LF_AFTER(C_MODULE, 61440),	/* ts.c */
	C_END = LF_AFTER(C_SECTION, 4096)
};
_Static_assert(A_END <= LF_BLOCK && B_END <= LF_BLOCK && C_END <= LF_BLOCK, "the blocks are too small");
extern uint8_t *lf_block[3];
int lf_take(void);		/* -1: no memory */
void lf_give(void);
#endif
