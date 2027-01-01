/*
 * softcam.h: descrambling is the business of a softcam the owner runs with their own subscription card (e.g. OSCam,
 * dvbapi with pmt_mode 4; not part of the image).  The application only tells it which programme is watched, as a CI
 * module is told (CA PMT, EN 50221); the softcam reads the ECMs itself and sets the control words through ca0.  No
 * keys, cards or network sharing here.
 */
#ifndef APPLICATION_SOFTCAM_H
#define APPLICATION_SOFTCAM_H

#include <stdint.h>

int softcam_watch(const uint8_t *pmt, int len);	/* a PMT section; 0: not scrambled or no softcam running */
void softcam_off(void);			/* nothing is watched */
void softcam_record(int sid);		/* also keep this programme descrambled; 0: no longer */
int softcam_active(void);
void softcam_tick(uint32_t now_ms);	/* a softcam that was restarted is told again */

#endif
