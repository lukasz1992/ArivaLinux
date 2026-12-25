#ifndef __ALI_DVB_H
#define __ALI_DVB_H

struct dvb_adapter;
struct dvb_frontend;
struct i2c_adapter;

#include <linux/types.h>

enum ali_demod { ALI_DEMOD_NONE, ALI_DEMOD_S3505 };
enum ali_tuner { ALI_TUNER_NONE, ALI_TUNER_M3031 };

/* The board's satellite front end; platform data of the demodulator and the DMX (ali_board.dvb). */
struct ali_dvb_platform_data {
	enum ali_demod demod;
	enum ali_tuner tuner;
	int tuner_bus;		/* I2C adapter number of the tuner */
	u8 tuner_addr;		/* its 7-bit address */
	u8 ts_input;		/* TSI input the demodulator feeds: 0..3 = SPI 0..3, 4..7 = SSI 0..3 */
	u8 ts_attr;		/* that input's attribute register: bit 7 = on, SYNC/VALID polarity */
};

/* the DVB adapter registered by the S3505 demodulator driver, NULL until it has probed; put it when done */
struct dvb_adapter *ali_s3505_adapter_get(void);
void ali_s3505_adapter_put(struct dvb_adapter *adapter);

/* M3031 tuner */
struct dvb_frontend *ali_m3031_attach(struct dvb_frontend *fe, struct i2c_adapter *adapter, u8 addr);
/* tune to freq MHz for sym kBaud; *freq_err = real LO - freq, in 1/256 MHz */
int ali_m3031_tune(struct dvb_frontend *fe, u32 freq, u32 sym, int *freq_err);
/* input level in dBm from the demodulator AGC word and the tuner gain state */
int ali_m3031_level(struct dvb_frontend *fe, u8 demod_agc, int *dbm);

#endif /* __ALI_DVB_H */
