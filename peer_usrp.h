/*
 * USRP peer -- the UDP audio link of AllStar chan_usrp and DVSwitch
 * Analog_Bridge: 32-byte header (network order: "USRP", seq, memory, keyup,
 * talkgroup, type, mpxid, reserved) + 160 samples of 8 kHz s16 LE (20 ms).
 * PTT is the keyup flag of each packet; no VOX.
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef PEER_USRP_H
#define PEER_USRP_H

#include <stdint.h>
#include "config.h"

#define USRP_PCM_SAMPLES 160 /* 20 ms @ 8 kHz, matches CODEC_PCM_SAMPLES */

typedef struct {
    adn_bridge_peer_usrp_t cfg;
    int open;
    int fd;
    unsigned char dst[16]; /* struct sockaddr_in of `remote` */
    uint32_t seq;
    int keyed;             /* we are sending keyup=1 to the far end */
    uint32_t last_tx_ms;
    int16_t pcm_in[USRP_PCM_SAMPLES];
    int pcm_in_count;
} peer_usrp_t;

int peer_usrp_open(peer_usrp_t *p, const adn_bridge_peer_usrp_t *cfg);
void peer_usrp_close(peer_usrp_t *p);
/* Releases the far end's PTT if no audio was sent for a while. */
void peer_usrp_tick(peer_usrp_t *p);
/* Reads one inbound packet; stages 160 samples in pcm_in while keyed. */
int peer_usrp_poll(peer_usrp_t *p, int timeout_ms);
int peer_usrp_read_pcm(peer_usrp_t *p, int16_t *pcm, int max_samples);
/* Sends `samples` of PCM as keyup=1 voice packets (160 each, zero-padded). */
int peer_usrp_write_pcm(peer_usrp_t *p, const int16_t *pcm, int samples);
/* Call end: one keyup=0 packet releases the far end's PTT. */
void peer_usrp_flush_pcm(peer_usrp_t *p);
void peer_usrp_drop_pcm_in(peer_usrp_t *p);
void peer_usrp_on_sigint(peer_usrp_t *p);
/* "host:port" or "port" -> 0 on success. Exposed for tests. */
int peer_usrp_parse_endpoint(const char *s, void *sockaddr_in_out, int need_host);

#endif
