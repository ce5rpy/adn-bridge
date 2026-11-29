/*
 * AMBE+2 vocoder port: a remote DV3000 / AMBEServer, or the local mbelib-neo codec.
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef ADN_BRIDGE_VOCODER_H
#define ADN_BRIDGE_VOCODER_H

#include <stdint.h>
#include <netinet/in.h>

#define VOC_PCM_SAMPLES 160 /* 20 ms @ 8 kHz */
#define VOC_AMBE_BYTES  7   /* 49-bit DMR AMBE */

typedef struct vocoder vocoder_t;
typedef struct vocoder_mbelib vocoder_mbelib_t;

typedef struct {
    /* PCM s16 (host endian) 160 samples -> 7-byte raw (deinterleaved) AMBE. */
    int (*encode)(vocoder_t *v, const int16_t pcm[VOC_PCM_SAMPLES], uint8_t ambe[VOC_AMBE_BYTES]);
    /* 7-byte raw (deinterleaved) AMBE -> PCM s16 160 samples. */
    int (*decode)(vocoder_t *v, const uint8_t ambe[VOC_AMBE_BYTES], int16_t pcm[VOC_PCM_SAMPLES]);
    void (*close)(vocoder_t *v);
} vocoder_ops_t;

struct vocoder {
    const vocoder_ops_t *ops;
    int ready;
    int sock;
    struct sockaddr_in peer;
    char host[128];
    int port;
    vocoder_mbelib_t *mbelib;
};

int vocoder_open_remote(vocoder_t *v, const char *host, int port);
/* Fails with a logged reason when built without WITH_MBELIB=1. */
int vocoder_open_mbelib(vocoder_t *v);

static inline int vocoder_is_ready(const vocoder_t *v)
{
    return v && v->ops && v->ready;
}

static inline int vocoder_encode(vocoder_t *v, const int16_t pcm[VOC_PCM_SAMPLES], uint8_t ambe[VOC_AMBE_BYTES])
{
    return vocoder_is_ready(v) ? v->ops->encode(v, pcm, ambe) : -1;
}

static inline int vocoder_decode(vocoder_t *v, const uint8_t ambe[VOC_AMBE_BYTES], int16_t pcm[VOC_PCM_SAMPLES])
{
    return vocoder_is_ready(v) ? v->ops->decode(v, ambe, pcm) : -1;
}

static inline void vocoder_close(vocoder_t *v)
{
    if (v && v->ops)
        v->ops->close(v);
}

#endif
