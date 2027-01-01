/* panel.h: the front panel (drivers/auxdisplay/fd650.c): four 7-segment digits and three LEDs on their points.  Only
 * changes are written.  The PC build traces them (APP_TRACE=1). */
#ifndef APPLICATION_PANEL_H
#define APPLICATION_PANEL_H

enum { PANEL_RED, PANEL_GREEN, PANEL_COLON, PANEL_LEDS };

void panel_text(const char *four);		/* four characters; digits and blanks here */
void panel_brightness(int level);		/* 0..7 */
void panel_led(int led, int on);

#endif
