/* fe_net.h: the virtual tuner (fe_net.c), for fe.c */
#ifndef DVB_FE_NET_H
#define DVB_FE_NET_H

int net_tuner(void);			/* it is used in place of the box's own */
int net_tuner_tune(const struct tp *tp, int diseqc_port);
int net_tuner_lock(void);
void net_tuner_stop(void);
void net_tuner_pid(uint16_t pid);

#endif
