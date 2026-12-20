/*
 * USRP peer: endpoint parsing and a loopback round trip (keyup in, PCM out,
 * keyup=0 on flush). No AllStar/DVSwitch needed.
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "peer_usrp.h"
#include "config.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void put_hdr(unsigned char *pkt, uint32_t seq, uint32_t keyup)
{
    uint32_t v[7] = { htonl(seq), 0, htonl(keyup), 0, 0, 0, 0 };

    memcpy(pkt, "USRP", 4);
    memcpy(pkt + 4, v, sizeof(v));
}

static void test_parse(void)
{
    struct sockaddr_in sa;

    CHECK(peer_usrp_parse_endpoint("34001", &sa, 0) == 0 && ntohs(sa.sin_port) == 34001);
    CHECK(peer_usrp_parse_endpoint("127.0.0.1:32001", &sa, 1) == 0 && ntohs(sa.sin_port) == 32001);
    CHECK(peer_usrp_parse_endpoint("34001", &sa, 1) != 0);       /* remote needs a host */
    CHECK(peer_usrp_parse_endpoint("127.0.0.1:0", &sa, 1) != 0);
    CHECK(peer_usrp_parse_endpoint("nohost:123", &sa, 1) != 0);
}

static void test_loopback(void)
{
    adn_bridge_peer_usrp_t cfg;
    peer_usrp_t p;
    struct sockaddr_in far, to;
    struct timeval tv = { 1, 0 };
    unsigned char pkt[32 + 320], rx[2048];
    int16_t pcm[160], out[160];
    int fd, i, n;
    uint32_t keyup;

    /* the "far end" (AllStar) socket */
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&far, 0, sizeof(far));
    far.sin_family = AF_INET;
    far.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    far.sin_port = htons(39542);
    CHECK(bind(fd, (struct sockaddr *)&far, sizeof(far)) == 0);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.listen, sizeof(cfg.listen), "127.0.0.1:39541");
    snprintf(cfg.remote, sizeof(cfg.remote), "127.0.0.1:39542");
    cfg.gain = 1.0f;
    CHECK(peer_usrp_open(&p, &cfg) == 0);

    /* far end keys up: one voice frame must be staged */
    put_hdr(pkt, 1, 1);
    for (i = 0; i < 160; i++) {
        pkt[32 + 2 * i] = (unsigned char)(i & 0xff);
        pkt[32 + 2 * i + 1] = 0;
    }
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons(39541);
    sendto(fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&to, sizeof(to));
    CHECK(peer_usrp_poll(&p, 500) == 160);
    CHECK(peer_usrp_read_pcm(&p, out, 160) == 160 && out[5] == 5 && out[159] == 159);

    /* far end unkeys: nothing staged */
    put_hdr(pkt, 2, 0);
    sendto(fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&to, sizeof(to));
    CHECK(peer_usrp_poll(&p, 500) == 0);

    /* bridge transmits: keyup=1 voice packet with our samples */
    for (i = 0; i < 160; i++)
        pcm[i] = (int16_t)(1000 + i);
    CHECK(peer_usrp_write_pcm(&p, pcm, 160) == 160);
    n = (int)recv(fd, rx, sizeof(rx), 0);
    memcpy(&keyup, rx + 12, 4);
    CHECK(n == 352 && memcmp(rx, "USRP", 4) == 0 && ntohl(keyup) == 1);
    CHECK((int16_t)(rx[32] | (rx[33] << 8)) == 1000);

    /* call end: keyup=0 */
    peer_usrp_flush_pcm(&p);
    n = (int)recv(fd, rx, sizeof(rx), 0);
    memcpy(&keyup, rx + 12, 4);
    CHECK(n == 352 && ntohl(keyup) == 0);

    peer_usrp_close(&p);
    close(fd);
}

int main(void)
{
    test_parse();
    test_loopback();
    printf("USRP peer: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
