/*
 * USRP wire adapter: PCM read/write only, hand off to media_core.
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "adapters/usrp.h"

int adapter_usrp_read_pcm(peer_usrp_t *u, int16_t *pcm, int max_samples)
{
    return peer_usrp_read_pcm(u, pcm, max_samples);
}

int adapter_usrp_egress_pcm(peer_usrp_t *u, const int16_t *pcm, int samples)
{
    return peer_usrp_write_pcm(u, pcm, samples);
}
