/* lgenc.h: encoder of a .lg logo file.
 *
 * .lg format (bytes; this is what the set-top box reads, decoder in lgdec.h):
 *   0  'L' 'G'                 magic
 *   2  2                       version
 *   3  n (1 or 2)              number of pictures
 *   4  n entries of 7 bytes:   code (0 = 160x120, 1 = 80x60), x0, y0, w, h, len (2 bytes, little endian)
 *   then the pictures' token data in entry order.  A token t = index<<4 | (run-1): index 0..15 (0 transparent,
 *   1..15 logo_pal), run 1..16, row-major over the crop; the data of a picture is exactly its tokens.
 * A file with n = 2 has both sizes; n = 1 (code 1 only) is the 80x60 picture alone.
 */
#ifndef LGENC_H
#define LGENC_H
#include <stddef.h>
#include <stdint.h>
#include "lgdec.h"	/* LG_FILE_MAX */
/* the dark-logo plate, applied in place to both canvases: canvas 160x120 and 80x60 (indices).  plated[k] set when the
 * picture got a plate.  Returns -1 when the 80x60 canvas is empty (nothing to store). */
int lg_prepare(uint8_t *c160, uint8_t *c80, int plated[2]);
/* the file: full = 1 for both sizes (c160 must not be empty), 0 for the 80x60 only.  out: LG_FILE_MAX bytes.
 * Returns 0, or -1 when a picture needed is empty. */
int lg_build(const uint8_t *c160, const uint8_t *c80, int full, uint8_t *out, size_t *len);
/* JFFS2 cost of a file in the directory (bytes of flash, as in the limit): the rule of the task */
unsigned long lg_cost(unsigned long size, unsigned long namelen);
#endif
