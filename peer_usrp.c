/*
 * USRP peer (AllStar chan_usrp / DVSwitch Analog_Bridge). See peer_usrp.h.
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "peer_usrp.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "log.h"

#define USRP_HDR            32
#define USRP_TYPE_VOICE     0
#define USRP_UNKEY_AFTER_MS 300

static uint32_t usrp_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

static void usrp_gain(int16_t *pcm, int n, float gain)
{
    int i;

    if (gain == 1.0f)
        return;
    for (i = 0; i < n; i++) {
        float v = (float)pcm[i] * gain;

        if (v > 32767.0f)
            v = 32767.0f;
        else if (v < -32768.0f)
            v = -32768.0f;
        pcm[i] = (int16_t)v;
    }
}

int peer_usrp_parse_endpoint(const char *s, void *out, int need_host)
{
    struct sockaddr_in *sa = (struct sockaddr_in *)out;
    char buf[96];
    char *colon;
    int port;

    if (!s || !s[0] || !sa)
        return -1;
    memset(sa, 0, sizeof(*sa));
    sa->sin_family = AF_INET;
    snprintf(buf, sizeof(buf), "%s", s);
    colon = strrchr(buf, ':');
    if (colon) {
        *colon = '\0';
        port = atoi(colon + 1);
        if (inet_pton(AF_INET, buf, &sa->sin_addr) != 1)
            return -1;
    } else {
        if (need_host)
            return -1;
        port = atoi(buf);
        sa->sin_addr.s_addr = htonl(INADDR_ANY);
    }
    if (port <= 0 || port > 65535)
        return -1;
    sa->sin_port = htons((uint16_t)port);
    return 0;
}

static void usrp_send(peer_usrp_t *p, int keyup, const int16_t *pcm)
{
    unsigned char pkt[USRP_HDR + USRP_PCM_SAMPLES * 2];
    uint32_t v[7];
    int i;

    v[0] = htonl(++p->seq);
    v[1] = 0;
    v[2] = htonl(keyup ? 1u : 0u);
    v[3] = 0;
    v[4] = htonl(USRP_TYPE_VOICE);
    v[5] = 0;
    v[6] = 0;
    memcpy(pkt, "USRP", 4);
    memcpy(pkt + 4, v, sizeof(v));
    for (i = 0; i < USRP_PCM_SAMPLES; i++) {
        int16_t x = pcm ? pcm[i] : 0;

        pkt[USRP_HDR + 2 * i] = (unsigned char)(x & 0xff);
        pkt[USRP_HDR + 2 * i + 1] = (unsigned char)((x >> 8) & 0xff);
    }
    (void)sendto(p->fd, pkt, sizeof(pkt), 0, (const struct sockaddr *)p->dst,
                 sizeof(struct sockaddr_in));
}

static void usrp_unkey(peer_usrp_t *p)
{
    if (p->keyed) {
        usrp_send(p, 0, NULL);
        p->keyed = 0;
        LOG_USRP_DEBUG("usrp: unkey\n");
    }
}

int peer_usrp_open(peer_usrp_t *p, const adn_bridge_peer_usrp_t *cfg)
{
    struct sockaddr_in local, dst;
    int one = 1;

    if (!p || !cfg)
        return -1;
    memset(p, 0, sizeof(*p));
    p->cfg = *cfg;
    p->fd = -1;
    if (peer_usrp_parse_endpoint(cfg->listen, &local, 0) != 0) {
        LOG_USRP_ERROR("usrp: bad listen '%s' (port or host:port)\n", cfg->listen);
        return -1;
    }
    if (peer_usrp_parse_endpoint(cfg->remote, &dst, 1) != 0) {
        LOG_USRP_ERROR("usrp: bad remote '%s' (host:port)\n", cfg->remote);
        return -1;
    }
    p->fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (p->fd < 0) {
        LOG_USRP_ERROR("usrp: socket failed\n");
        return -1;
    }
    setsockopt(p->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(p->fd, (struct sockaddr *)&local, sizeof(local)) != 0) {
        LOG_USRP_ERROR("usrp: bind '%s' failed\n", cfg->listen);
        close(p->fd);
        p->fd = -1;
        return -1;
    }
    fcntl(p->fd, F_SETFL, fcntl(p->fd, F_GETFL, 0) | O_NONBLOCK);
    memcpy(p->dst, &dst, sizeof(dst));
    p->open = 1;
    LOG_USRP_INFO("usrp: listening on %s, sending to %s\n", cfg->listen, cfg->remote);
    return 0;
}

void peer_usrp_close(peer_usrp_t *p)
{
    if (!p || !p->open)
        return;
    usrp_unkey(p);
    close(p->fd);
    p->fd = -1;
    p->open = 0;
}

void peer_usrp_tick(peer_usrp_t *p)
{
    /* Never leave the far end keyed up if the bridge stops feeding audio. */
    if (p && p->open && p->keyed && usrp_now_ms() - p->last_tx_ms > USRP_UNKEY_AFTER_MS)
        usrp_unkey(p);
}

int peer_usrp_poll(peer_usrp_t *p, int timeout_ms)
{
    unsigned char pkt[2048];
    struct pollfd pfd;
    ssize_t n;
    uint32_t keyup, type;
    int16_t buf[USRP_PCM_SAMPLES];
    int i;

    if (!p || !p->open)
        return 0;
    pfd.fd = p->fd;
    pfd.events = POLLIN;
    if (poll(&pfd, 1, timeout_ms > 0 ? timeout_ms : 0) <= 0)
        return 0;
    n = recv(p->fd, pkt, sizeof(pkt), 0);
    if (n < USRP_HDR || memcmp(pkt, "USRP", 4) != 0)
        return 0;
    memcpy(&keyup, pkt + 12, 4);
    memcpy(&type, pkt + 20, 4);
    keyup = ntohl(keyup);
    type = ntohl(type);
    if (type != USRP_TYPE_VOICE)
        return 0; /* text/TLV metadata: not used */
    if (!keyup || n < USRP_HDR + USRP_PCM_SAMPLES * 2) {
        p->pcm_in_count = 0;
        return 0; /* unkey: the core ends the call after its capture hang */
    }
    for (i = 0; i < USRP_PCM_SAMPLES; i++)
        buf[i] = (int16_t)(pkt[USRP_HDR + 2 * i] | (pkt[USRP_HDR + 2 * i + 1] << 8));
    usrp_gain(buf, USRP_PCM_SAMPLES, p->cfg.gain);
    memcpy(p->pcm_in, buf, sizeof(buf));
    p->pcm_in_count = USRP_PCM_SAMPLES;
    return p->pcm_in_count;
}

int peer_usrp_read_pcm(peer_usrp_t *p, int16_t *pcm, int max_samples)
{
    int n;

    if (!p || !pcm || max_samples <= 0 || p->pcm_in_count <= 0)
        return 0;
    n = p->pcm_in_count < max_samples ? p->pcm_in_count : max_samples;
    memcpy(pcm, p->pcm_in, (size_t)n * sizeof(int16_t));
    p->pcm_in_count = 0;
    return n;
}

int peer_usrp_write_pcm(peer_usrp_t *p, const int16_t *pcm, int samples)
{
    int done = 0;

    if (!p || !p->open || !pcm || samples <= 0)
        return 0;
    while (done < samples) {
        int16_t frame[USRP_PCM_SAMPLES];
        int k = samples - done < USRP_PCM_SAMPLES ? samples - done : USRP_PCM_SAMPLES;

        memset(frame, 0, sizeof(frame));
        memcpy(frame, pcm + done, (size_t)k * sizeof(int16_t));
        usrp_send(p, 1, frame);
        done += k;
    }
    p->keyed = 1;
    p->last_tx_ms = usrp_now_ms();
    return samples;
}

void peer_usrp_flush_pcm(peer_usrp_t *p)
{
    if (p && p->open)
        usrp_unkey(p);
}

void peer_usrp_drop_pcm_in(peer_usrp_t *p)
{
    if (p)
        p->pcm_in_count = 0;
}

void peer_usrp_on_sigint(peer_usrp_t *p)
{
    if (p && p->open)
        usrp_unkey(p);
}
