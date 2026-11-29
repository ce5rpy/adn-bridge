/*
 * Local AMBE+2 (DMR 3600x2450) codec from mbelib-neo -- WITH_MBELIB=1 builds only.
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 */

#include "vocoder.h"
#include "log.h"

#ifdef WITH_MBELIB

#include <stdlib.h>
#include <string.h>

#include <mbelib-neo/mbelib.h>
#include <mbelib-neo/version.h>

/* Each slot owns its codec state: mbelib is reentrant only per stream. */
struct vocoder_mbelib {
    mbe_ambe2450_encoder *enc;
    mbe_parms enc_cur, enc_prev, enc_unused;
    mbe_parms dec_cur, dec_prev, dec_enhanced;
    unsigned enc_ok, enc_fail, dec_ok, dec_fail;
};

/* The 7-byte AMBE is ModeConv's a(12)|b(12)|c(25), MSB first: mbelib's ambe_d order as is
 * (DV3000's INTERLEAVE49 is a wire format of the remote backend only). */
static void ambe7_to_bits(const uint8_t ambe[VOC_AMBE_BYTES], char bits[49])
{
    int i;

    for (i = 0; i < 49; i++)
        bits[i] = (char)((ambe[i / 8] >> (7 - i % 8)) & 1);
}

static void bits_to_ambe7(const char bits[49], uint8_t ambe[VOC_AMBE_BYTES])
{
    int i;

    memset(ambe, 0, VOC_AMBE_BYTES);
    for (i = 0; i < 49; i++)
        if (bits[i])
            ambe[i / 8] |= (uint8_t)(1u << (7 - i % 8));
}

static int mbelib_encode(vocoder_t *v, const int16_t pcm[VOC_PCM_SAMPLES], uint8_t ambe[VOC_AMBE_BYTES])
{
    vocoder_mbelib_t *m = v->mbelib;
    char bits[49];

    if (mbe_encodeAmbe2450ParmsShort(m->enc, pcm, bits, &m->enc_cur, &m->enc_prev) < 0) {
        if (m->enc_fail++ % 50 == 0)
            LOG_VOC_WARNING("vocoder (mbelib): encode failed (ok/fail=%u/%u)\n", m->enc_ok, m->enc_fail);
        return -1;
    }
    mbe_moveMbeParms(&m->enc_cur, &m->enc_prev);
    bits_to_ambe7(bits, ambe);
    m->enc_ok++;
    return 0;
}

static int mbelib_decode(vocoder_t *v, const uint8_t ambe[VOC_AMBE_BYTES], int16_t pcm[VOC_PCM_SAMPLES])
{
    vocoder_mbelib_t *m = v->mbelib;
    mbe_process_result result;
    char bits[49];

    ambe7_to_bits(ambe, bits);
    mbe_initProcessResult(&result);
    if (mbe_processAmbe2450Data(pcm, &result, bits, &m->dec_cur, &m->dec_prev, &m->dec_enhanced) < 0) {
        if (m->dec_fail++ % 50 == 0)
            LOG_VOC_WARNING("vocoder (mbelib): decode failed (ok/fail=%u/%u)\n", m->dec_ok, m->dec_fail);
        return -1;
    }
    m->dec_ok++;
    return 0;
}

static void mbelib_close(vocoder_t *v)
{
    vocoder_mbelib_t *m = v->mbelib;

    if (!m)
        return;
    LOG_VOC_INFO("vocoder (mbelib) stats: enc ok/fail=%u/%u dec ok/fail=%u/%u\n",
                 m->enc_ok, m->enc_fail, m->dec_ok, m->dec_fail);
    mbe_ambe2450EncoderFree(m->enc);
    free(m);
    v->mbelib = NULL;
    v->ready = 0;
}

static const vocoder_ops_t mbelib_ops = { mbelib_encode, mbelib_decode, mbelib_close };

int vocoder_open_mbelib(vocoder_t *v)
{
    vocoder_mbelib_t *m;

    memset(v, 0, sizeof(*v));
    v->sock = -1;
    m = calloc(1, sizeof(*m));
    if (!m || !(m->enc = mbe_ambe2450EncoderAlloc())) {
        free(m);
        LOG_VOC_ERROR("vocoder (mbelib): out of memory\n");
        return -1;
    }
    mbe_initMbeParms(&m->enc_cur, &m->enc_prev, &m->enc_unused);
    mbe_initMbeParms(&m->dec_cur, &m->dec_prev, &m->dec_enhanced);
    v->mbelib = m;
    v->ops = &mbelib_ops;
    v->ready = 1;
    LOG_VOC_INFO("vocoder ready: mbelib-neo %s (local AMBE+2)\n", MBELIB_VERSION);
    return 0;
}

#else

#include <string.h>

int vocoder_open_mbelib(vocoder_t *v)
{
    memset(v, 0, sizeof(*v));
    v->sock = -1;
    LOG_VOC_ERROR("vocoder: vocoder_backend = mbelib needs a build with WITH_MBELIB=1\n");
    return -1;
}

#endif
