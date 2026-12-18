#ifndef __ALI_DVB_H
#define __ALI_DVB_H

struct dvb_adapter;
struct dvb_frontend;
struct i2c_adapter;

#include <linux/types.h>

/* the DVB adapter registered by the S3505 demodulator driver, NULL until it has probed; put it when done */
struct dvb_adapter *ali_s3505_adapter_get(void);
void ali_s3505_adapter_put(struct dvb_adapter *adapter);

/* M3031 tuner */
struct dvb_frontend *ali_m3031_attach(struct dvb_frontend *fe, struct i2c_adapter *adapter);
/* tune to freq MHz for sym kBaud; *freq_err = real LO - freq, in 1/256 MHz */
int ali_m3031_tune(struct dvb_frontend *fe, u32 freq, u32 sym, int *freq_err);
/* input level in dBm from the demodulator AGC word and the tuner gain state */
int ali_m3031_level(struct dvb_frontend *fe, u8 demod_agc, int *dbm);

#endif /* __ALI_DVB_H */
