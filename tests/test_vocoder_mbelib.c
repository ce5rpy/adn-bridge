/*
 * mbelib-neo vocoder backend against DVSI's AMBE+2 (md380-emu) on the same speech.
 *
 * tests/data/speech.pcm is synthetic speech (8 kHz s16le); speech.md380.ambe is what
 * md380-emu encodes it to (7-byte raw AMBE per 20 ms) and speech.md380.pcm what
 * md380-emu decodes those bits back to.
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log.h"
#include "vocoder.h"

#define N VOC_PCM_SAMPLES

static int failures;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
            fprintf(stderr, __VA_ARGS__);                                      \
            fprintf(stderr, "\n");                                             \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static void *load(const char *path, size_t unit, size_t *count)
{
    FILE *f = fopen(path, "rb");
    long size;
    void *buf;

    if (!f) {
        perror(path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    rewind(f);
    buf = malloc((size_t)size);
    if (fread(buf, 1, (size_t)size, f) != (size_t)size)
        exit(1);
    fclose(f);
    *count = (size_t)size / unit;
    return buf;
}

static double rms(const int16_t *s, size_t n)
{
    double acc = 0;
    size_t i;

    for (i = 0; i < n; i++)
        acc += (double)s[i] * s[i];
    return sqrt(acc / (double)n);
}

static double level_db(const int16_t *x, const int16_t *ref, size_t n)
{
    return 20 * log10(rms(x, n) / rms(ref, n));
}

/* Vocoders do not keep the waveform: compare the log-energy envelope of 20 ms frames,
 * at the best lag of up to max_lag frames (the encoder delays speech by ~10 ms). */
static double envelope_corr(const int16_t *x, const int16_t *ref, size_t frames, int max_lag)
{
    double best = -1;
    int lag;

    for (lag = 0; lag <= max_lag; lag++) {
        double sx = 0, sr = 0, sxx = 0, srr = 0, sxr = 0, c;
        size_t i, n = frames - (size_t)lag;

        for (i = 0; i < n; i++) {
            double ex = log(1 + rms(x + (i + (size_t)lag) * N, N));
            double er = log(1 + rms(ref + i * N, N));

            sx += ex; sr += er; sxx += ex * ex; srr += er * er; sxr += ex * er;
        }
        c = (n * sxr - sx * sr) / sqrt((n * sxx - sx * sx) * (n * srr - sr * sr));
        if (c > best)
            best = c;
    }
    return best;
}

static void test_decode_matches_dvsi(const uint8_t (*ambe)[VOC_AMBE_BYTES], const int16_t *dvsi, size_t frames)
{
    vocoder_t v;
    int16_t *pcm = calloc(frames * N, sizeof(int16_t));
    size_t i;
    double db, corr;

    CHECK(vocoder_open_mbelib(&v) == 0, "open");
    for (i = 0; i < frames; i++)
        CHECK(vocoder_decode(&v, ambe[i], pcm + i * N) == 0, "decode frame %zu", i);
    vocoder_close(&v);
    db = level_db(pcm, dvsi, frames * N);
    corr = envelope_corr(pcm, dvsi, frames, 0);
    printf("decode vs DVSI: level %+.2f dB, envelope corr %.3f\n", db, corr);
    CHECK(fabs(db) < 1.0, "decoded level %+.2f dB off DVSI's", db);
    CHECK(corr > 0.97, "decoded envelope corr %.3f", corr);
    free(pcm);
}

static void test_encode_round_trip(const int16_t *speech, size_t frames)
{
    vocoder_t v;
    uint8_t ambe[VOC_AMBE_BYTES];
    int16_t *pcm = calloc(frames * N, sizeof(int16_t));
    size_t i;
    double db, corr;

    CHECK(vocoder_open_mbelib(&v) == 0, "open");
    for (i = 0; i < frames; i++) {
        CHECK(vocoder_encode(&v, speech + i * N, ambe) == 0, "encode frame %zu", i);
        CHECK(vocoder_decode(&v, ambe, pcm + i * N) == 0, "decode frame %zu", i);
    }
    vocoder_close(&v);
    db = level_db(pcm, speech, frames * N);
    corr = envelope_corr(pcm, speech, frames, 2);
    printf("encode+decode vs input: level %+.2f dB, envelope corr %.3f\n", db, corr);
    CHECK(fabs(db) < 3.0, "round-trip level %+.2f dB off the input", db);
    CHECK(corr > 0.9, "round-trip envelope corr %.3f", corr);
    free(pcm);
}

/* Two PCM peers run one vocoder each: interleaving them must not change either stream. */
static void test_instances_keep_their_own_state(const uint8_t (*ambe)[VOC_AMBE_BYTES], const int16_t *speech,
                                                size_t frames)
{
    vocoder_t solo, a, b;
    uint8_t solo_bits[VOC_AMBE_BYTES], a_bits[VOC_AMBE_BYTES], b_bits[VOC_AMBE_BYTES];
    int16_t solo_pcm[N], a_pcm[N], b_pcm[N];
    size_t i, half = frames / 2;
    int same_bits = 1, same_pcm = 1;

    CHECK(vocoder_open_mbelib(&solo) == 0 && vocoder_open_mbelib(&a) == 0 && vocoder_open_mbelib(&b) == 0,
          "open");
    for (i = 0; i < half; i++) {
        vocoder_encode(&solo, speech + i * N, solo_bits);
        vocoder_decode(&solo, ambe[i], solo_pcm);
        vocoder_encode(&a, speech + i * N, a_bits);
        vocoder_encode(&b, speech + (half + i) * N, b_bits);
        vocoder_decode(&a, ambe[i], a_pcm);
        vocoder_decode(&b, ambe[half + i], b_pcm);
        same_bits &= memcmp(solo_bits, a_bits, sizeof(a_bits)) == 0;
        same_pcm &= memcmp(solo_pcm, a_pcm, sizeof(a_pcm)) == 0;
    }
    vocoder_close(&solo);
    vocoder_close(&a);
    vocoder_close(&b);
    CHECK(same_bits, "a second encoder changed the first one's bits");
    CHECK(same_pcm, "a second decoder changed the first one's audio");
}

int main(void)
{
    size_t frames, n_ambe, n_dvsi;
    int16_t *speech = load("tests/data/speech.pcm", N * sizeof(int16_t), &frames);
    uint8_t (*ambe)[VOC_AMBE_BYTES] = load("tests/data/speech.md380.ambe", VOC_AMBE_BYTES, &n_ambe);
    int16_t *dvsi = load("tests/data/speech.md380.pcm", N * sizeof(int16_t), &n_dvsi);

    log_set_level(LOG_LEVEL_WARNING);
    if (n_ambe != frames || n_dvsi != frames) {
        fprintf(stderr, "fixture sizes differ\n");
        return 1;
    }
    test_decode_matches_dvsi(ambe, dvsi, frames);
    test_encode_round_trip(speech, frames);
    test_instances_keep_their_own_state(ambe, speech, frames);
    printf("vocoder mbelib: %d failures\n", failures);
    return failures != 0;
}
