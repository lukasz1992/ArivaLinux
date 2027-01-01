/* logopal.h: the 15 colours of every logo (logo_pal[1..15]; [0] = transparent).  Made by palgen.py from
 * the 197 captured pictures (weighted k-means, alpha-weighted 2x2 colours).  Shared by logofetch and the app. */
#ifndef LOGOPAL_H
#define LOGOPAL_H
#include <stdint.h>
static const uint32_t logo_pal[16] = {
	0x00000000,
	0xFFFBFBFC,
	0xFF070607,
	0xFF179EDB,
	0xFFF07125,
	0xFF9AE127,
	0xFFEE167C,
	0xFF19B51E,
	0xFF094CBB,
	0xFF726C77,
	0xFFEEC518,
	0xFFE41B1F,
	0xFFD235D7,
	0xFF2E2D5A,
	0xFF4DD1B3,
	0xFFCDA693,
};
#endif
