/* display.h: the HDMI output (sysfs of ali-hdmi and ali-vpo) and CEC (/dev/cec0).  The PC build traces what it would
 * write (APP_TRACE=1). */
#ifndef APPLICATION_DISPLAY_H
#define APPLICATION_DISPLAY_H

/* the HDMI rate follows the material (rate in 1/100 frames a second), only while the setting is "auto"; 0: back */
void display_match(int fps100);
int display_mode(int i);	/* 0 auto, then 720p50 1080i50 1080p50 720p60 1080i60 1080p60; 0: the driver refused */
void display_aspect(int i);	/* 0 letterbox, 1 pan and scan, 2 stretch */
void display_power(int on);	/* the HDMI output; CEC is not touched */
void cec_on(void);		/* wake the television and take its input */
void cec_off(void);		/* send it to standby */

#endif
