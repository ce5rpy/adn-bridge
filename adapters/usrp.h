#ifndef ADAPTER_USRP_H
#define ADAPTER_USRP_H

#include <stdint.h>
#include "peer_usrp.h"

int adapter_usrp_read_pcm(peer_usrp_t *u, int16_t *pcm, int max_samples);
int adapter_usrp_egress_pcm(peer_usrp_t *u, const int16_t *pcm, int samples);

#endif
