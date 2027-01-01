/*
 * ALi C3503D display output: HDMI transmitter platform data, the output-size
 * notification between the display/HDMI driver (drivers/video/fbdev/ali-hdmi.c)
 * and the layers (drivers/video/fbdev/ali-gma.c, drivers/media/ali-vpo.c), and the
 * layer order shared by all of them (arch/mips/ali-c3503d/dev-display.c).
 */
#ifndef __LINUX_PLATFORM_DATA_ALI_DISPLAY_H
#define __LINUX_PLATFORM_DATA_ALI_DISPLAY_H

#include <linux/notifier.h>
#include <linux/types.h>

/* Board wiring of the HDMI port: the DDC lines are GPIOs (bit-banged, as the vendor firmware does). */
struct ali_hdmi_platform_data {
	int ddc_sda, ddc_scl;		/* GPIO numbers */
	int ddc_bus;			/* i2c bus number given to the i2c-gpio adapter */
	const char *mode;		/* default output mode ("1080p50", ... or "auto") */
};

/* The display engine's current output (what the OSD layers are scaled to). */
struct ali_display_output {
	unsigned int width, height;
	bool interlaced;
};

/*
 * ali_display_set_output() stores the output and calls the notifier chain with
 * action 0 and a pointer to the new struct ali_display_output.
 */
void ali_display_get_output(struct ali_display_output *out);
void ali_display_set_output(const struct ali_display_output *out);
int ali_display_register_notifier(struct notifier_block *nb);
int ali_display_unregister_notifier(struct notifier_block *nb);

/*
 * Vertical blank of the output (the video unit's interrupt, ali-vpo.c): ali_display_vsync() is called once per field
 * or progressive frame, ali_display_wait_vsync() sleeps until the next call (-ETIMEDOUT without one).
 */
void ali_display_vsync(void);
int ali_display_wait_vsync(unsigned int timeout_ms);

/*
 * Layer order, 0xB80061E8 bits 13..0: a 2-bit depth per layer (higher is on top), each of 0..3 exactly once.
 * The only writer is ali_display_set_layer_order() (validation, lock); its one sysfs entry is
 * /sys/devices/platform/ali-vpo/layer_order (the register is in the VPO's block).  The GMA driver sets the default.
 */
#define ALI_LAYER_SHIFT_VIDEO	0	/* MP (ali-vpo) */
#define ALI_LAYER_SHIFT_GMA_S	4	/* GMA layer 1 (fb1) */
#define ALI_LAYER_SHIFT_GMA_F	8	/* GMA layer 0 (fb0) */
#define ALI_LAYER_SHIFT_AUXP	12
#define ALI_LAYER_ORDER_MASK	0x3333
#define ALI_LAYER_ORDER_DEFAULT	0x3210	/* video, layer 1, layer 0, AUXP from bottom to top */

/* -EINVAL unless every layer has a different depth */
int ali_display_set_layer_order(u32 order);
u32 ali_display_get_layer_order(void);

/*
 * HDMI audio: what the sound driver (sound/mips/ali-snd.c) feeds the transmitter.  ali_display_set_audio()
 * stores it and calls the hook the HDMI driver registered (process context; the hook may sleep), which sets the
 * transmitter's audio input (I2S PCM or S/PDIF bitstream), channel status, N/CTS and the audio-only mute.
 */
struct ali_hdmi_audio {
	unsigned int rate;		/* 32000, 44100, 48000 */
	bool bitstream;			/* IEC 61937 through the S/PDIF input, else LPCM through I2S */
	bool mute;			/* the transmitter sends zeros instead of the audio input */
};

void ali_display_get_audio(struct ali_hdmi_audio *audio);
void ali_display_set_audio(const struct ali_hdmi_audio *audio);
void ali_display_set_audio_hook(void (*hook)(void *priv, const struct ali_hdmi_audio *audio), void *priv);

/*
 * One OTP word (arch/mips/ali-c3503d/otp.c): byte offset @off, 4-aligned.  The HDMI PHY calibration is at 0x384
 * (bits 28..22).  -EPROBE_DEFER until the OTP device is up.
 */
int ali_otp_read_word(u32 off, u32 *val);

#endif
