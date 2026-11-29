/*
 * Unit tests for [peer.*] configuration.
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "config.h"

#include <stdio.h>
#include <string.h>

static int write_ini(const char *path, const char *body)
{
    FILE *fp = fopen(path, "w");

    if (!fp)
        return -1;
    fputs(body, fp);
    fclose(fp);
    return 0;
}

static int test_ysf_dmr_peers(void)
{
    const char *ini =
        "[peer.fusion]\n"
        "type = ysf\n"
        "enabled = true\n"
        "host = y.example\n"
        "port = 42000\n"
        "callsign = N0CALL\n"
        "dgid = 1\n"
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1234567\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1234\n"
        "password = secret\n"
        "options = TS2=1234;\n";
    adn_bridge_config_t cfg;
    char err[128];
    const adn_bridge_peer_t *dmr;
    const adn_bridge_peer_t *ysf;

    if (write_ini("/tmp/adn-test-peers.ini", ini) != 0)
        return 20;

    if (adn_bridge_config_load("/tmp/adn-test-peers.ini", &cfg, err, sizeof(err)) != 0)
        return 21;
    if (cfg.peer_count != 2)
        return 22;
    if (adn_bridge_config_valid(&cfg, err, sizeof(err)) != 0)
        return 23;
    if (adn_bridge_config_enabled_peer_count(&cfg) != 2)
        return 24;

    dmr = adn_bridge_config_find_peer(&cfg, ADN_BRIDGE_PEER_TYPE_DMR);
    ysf = adn_bridge_config_find_peer(&cfg, ADN_BRIDGE_PEER_TYPE_YSF);
    if (!dmr || !ysf)
        return 25;
    if (strcmp(adn_bridge_layout_name(&cfg), "1x dmr + 1x ysf") != 0)
        return 29;
    if (strcmp(dmr->name, "master") != 0 || dmr->u.dmr.tg != 1234)
        return 26;
    if (strcmp(ysf->name, "fusion") != 0 || ysf->u.ysf.dgid != 1)
        return 27;
    return 0;
}

static int test_reject_legacy_sections(void)
{
    const char *ini =
        "[bridge]\n"
        "mode = ysf-dmr\n"
        "[dmr]\n"
        "callsign = N0CALL\n"
        "dmrid = 1\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1\n"
        "password = x\n";
    adn_bridge_config_t cfg;
    char err[128];

    if (write_ini("/tmp/adn-test-legacy.ini", ini) != 0)
        return 30;
    if (adn_bridge_config_load("/tmp/adn-test-legacy.ini", &cfg, err, sizeof(err)) != 0)
        return 31;
    if (adn_bridge_config_valid(&cfg, err, sizeof(err)) == 0)
        return 32;
    return 0;
}

static int test_el_dmr_with_vocoder(void)
{
    const char *ini =
        "[peer.el]\n"
        "type = echolink\n"
        "enabled = true\n"
        "callsign = N0CALL-L\n"
        "password = secret\n"
        "bind_addr = 127.0.0.1\n"
        "vocoder_host = 127.0.0.1\n"
        "vocoder_port = 2460\n"
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1234567\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 9\n"
        "password = secret\n";
    adn_bridge_config_t cfg;
    char err[128];
    const adn_bridge_peer_t *el;

    if (write_ini("/tmp/adn-test-el-dmr.ini", ini) != 0)
        return 40;
    if (adn_bridge_config_load("/tmp/adn-test-el-dmr.ini", &cfg, err, sizeof(err)) != 0)
        return 41;
    if (adn_bridge_config_valid(&cfg, err, sizeof(err)) != 0)
        return 42;
    el = adn_bridge_config_find_peer(&cfg, ADN_BRIDGE_PEER_TYPE_ECHOLINK);
    if (!el || strcmp(el->u.el.vocoder_host, "127.0.0.1") != 0
        || el->u.el.vocoder_port != 2460)
        return 43;
    if (!adn_bridge_config_find_peer(&cfg, ADN_BRIDGE_PEER_TYPE_DMR))
        return 44;
    return 0;
}

static int test_reject_single_peer(void)
{
    const char *ini =
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1\n"
        "password = x\n";
    adn_bridge_config_t cfg;
    char err[128];

    if (write_ini("/tmp/adn-test-single.ini", ini) != 0)
        return 50;
    if (adn_bridge_config_load("/tmp/adn-test-single.ini", &cfg, err, sizeof(err)) != 0)
        return 51;
    if (adn_bridge_config_valid(&cfg, err, sizeof(err)) == 0)
        return 52;
    return 0;
}

static int test_reject_el_without_vocoder(void)
{
    const char *ini =
        "[peer.el]\n"
        "type = echolink\n"
        "enabled = true\n"
        "callsign = N0CALL-L\n"
        "password = secret\n"
        "bind_addr = 127.0.0.1\n"
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1\n"
        "password = x\n";
    adn_bridge_config_t cfg;
    char err[256];

    if (write_ini("/tmp/adn-test-el-no-voc.ini", ini) != 0)
        return 60;
    if (adn_bridge_config_load("/tmp/adn-test-el-no-voc.ini", &cfg, err, sizeof(err)) != 0)
        return 61;
    if (adn_bridge_config_valid(&cfg, err, sizeof(err)) == 0)
        return 62;
    return 0;
}

static int test_reject_vocoder_section(void)
{
    const char *ini =
        "[peer.el]\n"
        "type = echolink\n"
        "enabled = true\n"
        "callsign = N0CALL-L\n"
        "password = secret\n"
        "bind_addr = 127.0.0.1\n"
        "vocoder_host = 127.0.0.1\n"
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1\n"
        "password = x\n"
        "[vocoder.default]\n"
        "host = 127.0.0.1\n"
        "port = 2460\n";
    adn_bridge_config_t cfg;
    char err[256];

    if (write_ini("/tmp/adn-test-voc-section.ini", ini) != 0)
        return 70;
    if (adn_bridge_config_load("/tmp/adn-test-voc-section.ini", &cfg, err, sizeof(err)) == 0)
        return 71;
    return 0;
}

static int test_reject_vocoder_on_dmr_peer(void)
{
    const char *ini =
        "[peer.el]\n"
        "type = echolink\n"
        "enabled = true\n"
        "callsign = N0CALL-L\n"
        "password = secret\n"
        "bind_addr = 127.0.0.1\n"
        "vocoder_host = 127.0.0.1\n"
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1\n"
        "password = x\n"
        "vocoder_host = 127.0.0.1\n";
    adn_bridge_config_t cfg;
    char err[256];

    if (write_ini("/tmp/adn-test-voc-dmr.ini", ini) != 0)
        return 80;
    if (adn_bridge_config_load("/tmp/adn-test-voc-dmr.ini", &cfg, err, sizeof(err)) == 0)
        return 81;
    return 0;
}

/* Key order inside a section is free: keys before type= used to be dropped
 * silently (a freq written first ended up 000000000). */
static int test_keys_before_type(void)
{
    const char *ini =
        "[peer.el]\n"
        "vocoder_host = 127.0.0.1\n"
        "callsign = N0CALL-L\n"
        "type = echolink\n"
        "enabled = true\n"
        "password = secret\n"
        "bind_addr = 127.0.0.1\n"
        "[peer.master]\n"
        "freq = 445000000\n"
        "host = m.example\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1\n"
        "port = 62031\n"
        "tg = 1\n"
        "password = x\n";
    adn_bridge_config_t cfg;
    char err[256];

    if (write_ini("/tmp/adn-test-key-order.ini", ini) != 0)
        return 140;
    if (adn_bridge_config_load("/tmp/adn-test-key-order.ini", &cfg, err, sizeof(err)) != 0)
        return 141;
    if (strcmp(cfg.peers[1].u.dmr.freq, "445000000") != 0 || strcmp(cfg.peers[1].u.dmr.host, "m.example") != 0)
        return 142;
    if (strcmp(cfg.peers[0].u.el.vocoder_host, "127.0.0.1") != 0)
        return 143;
    return 0;
}

static int test_reject_conflicting_types(void)
{
    const char *ini =
        "[peer.a]\n"
        "type = dmr\n"
        "type = ysf\n";
    adn_bridge_config_t cfg;
    char err[256];

    if (write_ini("/tmp/adn-test-two-types.ini", ini) != 0)
        return 150;
    if (adn_bridge_config_load("/tmp/adn-test-two-types.ini", &cfg, err, sizeof(err)) == 0)
        return 151;
    return 0;
}

static int test_log_handlers_parsing(void)
{
    const char *ini =
        "[peer.fusion]\n"
        "type = ysf\n"
        "enabled = true\n"
        "host = y.example\n"
        "port = 42000\n"
        "callsign = N0CALL\n"
        "dgid = 1\n"
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1\n"
        "password = x\n"
        "[log]\n"
        "level = DEBUG\n"
        "handlers = console,file-timed\n"
        "file = /tmp/adn-test-log-output.log\n";
    adn_bridge_config_t cfg;
    char err[128];

    if (write_ini("/tmp/adn-test-log-handlers.ini", ini) != 0)
        return 90;
    if (adn_bridge_config_load("/tmp/adn-test-log-handlers.ini", &cfg, err, sizeof(err)) != 0)
        return 91;
    if (!cfg.log_output.handlers_set)
        return 92;
    if (!cfg.log_output.console || cfg.log_output.console_timed)
        return 93; /* console (untimed) requested */
    if (!cfg.log_output.file || !cfg.log_output.file_timed)
        return 94; /* file-timed requested */
    if (strcmp(cfg.log_output.file_path, "/tmp/adn-test-log-output.log") != 0)
        return 95;
    return 0;
}

static int test_log_handlers_null(void)
{
    const char *ini =
        "[peer.fusion]\n"
        "type = ysf\n"
        "enabled = true\n"
        "host = y.example\n"
        "port = 42000\n"
        "callsign = N0CALL\n"
        "dgid = 1\n"
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1\n"
        "password = x\n"
        "[log]\n"
        "handlers = null\n";
    adn_bridge_config_t cfg;
    char err[128];

    if (write_ini("/tmp/adn-test-log-null.ini", ini) != 0)
        return 96;
    if (adn_bridge_config_load("/tmp/adn-test-log-null.ini", &cfg, err, sizeof(err)) != 0)
        return 97;
    if (!cfg.log_output.handlers_set || cfg.log_output.console || cfg.log_output.file)
        return 98;
    return 0;
}

static int test_dmr_block_private_default_and_override(void)
{
    const char *ini_default =
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1234567\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1234\n"
        "password = secret\n";
    const char *ini_off =
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1234567\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1234\n"
        "password = secret\n"
        "block_private = false\n";
    adn_bridge_config_t cfg;
    char err[128];
    const adn_bridge_peer_t *dmr;

    if (write_ini("/tmp/adn-test-block-private-default.ini", ini_default) != 0)
        return 100;
    if (adn_bridge_config_load("/tmp/adn-test-block-private-default.ini", &cfg, err, sizeof(err)) != 0)
        return 101;
    dmr = adn_bridge_config_find_peer(&cfg, ADN_BRIDGE_PEER_TYPE_DMR);
    if (!dmr || dmr->u.dmr.block_private != 1)
        return 102;

    if (write_ini("/tmp/adn-test-block-private-off.ini", ini_off) != 0)
        return 103;
    if (adn_bridge_config_load("/tmp/adn-test-block-private-off.ini", &cfg, err, sizeof(err)) != 0)
        return 104;
    dmr = adn_bridge_config_find_peer(&cfg, ADN_BRIDGE_PEER_TYPE_DMR);
    if (!dmr || dmr->u.dmr.block_private != 0)
        return 105;
    return 0;
}

static int test_alsa_peer(void)
{
    const char *ini =
        "[peer.local]\n"
        "type = alsa\n"
        "enabled = true\n"
        "capture_device = plughw:1,0\n"
        "playback_device = plughw:1,0\n"
        "ptt_type = vox\n"
        "vox_threshold = 600\n"
        "vocoder_host = 127.0.0.1\n"
        "vocoder_port = 2461\n"
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1234567\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 9\n"
        "password = secret\n";
    adn_bridge_config_t cfg;
    char err[128];
    const adn_bridge_peer_t *alsa;

    if (write_ini("/tmp/adn-test-alsa.ini", ini) != 0)
        return 110;
    if (adn_bridge_config_load("/tmp/adn-test-alsa.ini", &cfg, err, sizeof(err)) != 0)
        return 111;
    if (adn_bridge_config_valid(&cfg, err, sizeof(err)) != 0)
        return 112;
    if (strcmp(adn_bridge_layout_name(&cfg), "1x dmr + 1x alsa") != 0)
        return 113;
    alsa = adn_bridge_config_find_peer(&cfg, ADN_BRIDGE_PEER_TYPE_ALSA);
    if (!alsa || strcmp(alsa->u.alsa.capture_device, "plughw:1,0") != 0
        || alsa->u.alsa.vox_threshold != 600)
        return 114;
    /* Defaults applied when not set in the INI. */
    if (alsa->u.alsa.gain != 1.0f || alsa->u.alsa.vox_hang_ms != 700)
        return 115;
    return 0;
}

static int test_reject_alsa_without_devices(void)
{
    const char *ini =
        "[peer.local]\n"
        "type = alsa\n"
        "enabled = true\n"
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1\n"
        "password = x\n";
    adn_bridge_config_t cfg;
    char err[128];

    if (write_ini("/tmp/adn-test-alsa-no-dev.ini", ini) != 0)
        return 120;
    if (adn_bridge_config_load("/tmp/adn-test-alsa-no-dev.ini", &cfg, err, sizeof(err)) != 0)
        return 121;
    if (adn_bridge_config_valid(&cfg, err, sizeof(err)) == 0)
        return 122;
    return 0;
}

/* Fase 2: an enabled ALSA peer now needs its own vocoder_host/vocoder_port
 * whenever the layout needs a vocoder at all (ALSA<->DMR/YSF always does) --
 * mirrors test_reject_el_without_vocoder for EchoLink. */
static int test_reject_alsa_without_vocoder(void)
{
    const char *ini =
        "[peer.local]\n"
        "type = alsa\n"
        "enabled = true\n"
        "capture_device = plughw:1,0\n"
        "playback_device = plughw:1,0\n"
        "ptt_type = vox\n"
        "[peer.master]\n"
        "type = dmr\n"
        "enabled = true\n"
        "callsign = N0CALL\n"
        "dmrid = 1\n"
        "host = m.example\n"
        "port = 62031\n"
        "tg = 1\n"
        "password = x\n";
    adn_bridge_config_t cfg;
    char err[256];

    if (write_ini("/tmp/adn-test-alsa-no-voc.ini", ini) != 0)
        return 130;
    if (adn_bridge_config_load("/tmp/adn-test-alsa-no-voc.ini", &cfg, err, sizeof(err)) != 0)
        return 131;
    if (adn_bridge_config_valid(&cfg, err, sizeof(err)) == 0)
        return 132;
    return 0;
}

static const char *EL_DMR_INI_HEAD =
    "[peer.el]\n"
    "type = echolink\n"
    "enabled = true\n"
    "callsign = N0CALL-L\n"
    "password = secret\n"
    "bind_addr = 127.0.0.1\n"
    "[peer.master]\n"
    "type = dmr\n"
    "enabled = true\n"
    "callsign = N0CALL\n"
    "dmrid = 1\n"
    "host = m.example\n"
    "port = 62031\n"
    "tg = 1\n"
    "password = x\n"
    "[peer.el]\n";

/* 0 = loads and validates, 1 = load fails, 2 = validation fails. */
static int el_dmr_vocoder_outcome(const char *vocoder_keys, adn_bridge_config_t *cfg)
{
    char ini[1024], err[256];

    snprintf(ini, sizeof(ini), "%s%s", EL_DMR_INI_HEAD, vocoder_keys);
    if (write_ini("/tmp/adn-test-el-backend.ini", ini) != 0)
        return -1;
    if (adn_bridge_config_load("/tmp/adn-test-el-backend.ini", cfg, err, sizeof(err)) != 0)
        return 1;
    return adn_bridge_config_valid(cfg, err, sizeof(err)) != 0 ? 2 : 0;
}

static int test_vocoder_backend(void)
{
    adn_bridge_config_t cfg;
    const adn_bridge_peer_t *el;

    if (el_dmr_vocoder_outcome("vocoder_backend = mbelib\n", &cfg) != 0)
        return 160;
    el = adn_bridge_config_find_peer(&cfg, ADN_BRIDGE_PEER_TYPE_ECHOLINK);
    if (!el || el->u.el.vocoder_backend != ADN_BRIDGE_VOCODER_MBELIB)
        return 161;
    if (el_dmr_vocoder_outcome("vocoder_host = 127.0.0.1\n", &cfg) != 0)
        return 162;
    el = adn_bridge_config_find_peer(&cfg, ADN_BRIDGE_PEER_TYPE_ECHOLINK);
    if (!el || el->u.el.vocoder_backend != ADN_BRIDGE_VOCODER_REMOTE)
        return 163;
    if (el_dmr_vocoder_outcome("vocoder_backend = remote\nvocoder_host = 127.0.0.1\n", &cfg) != 0)
        return 164;
    if (el_dmr_vocoder_outcome("vocoder_backend = remote\n", &cfg) != 2)
        return 165;
    if (el_dmr_vocoder_outcome("vocoder_backend = dv3000\nvocoder_host = 127.0.0.1\n", &cfg) != 1)
        return 166;
    if (el_dmr_vocoder_outcome("vocoder_backend = mbelib\nvocoder_host = 127.0.0.1\n", &cfg) != 2)
        return 167;
    return 0;
}

int main(void)
{
    int rc;

    rc = test_ysf_dmr_peers();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: ysf-dmr peers failed (%d)\n", rc);
        return 1;
    }
    rc = test_reject_legacy_sections();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: legacy reject failed (%d)\n", rc);
        return 2;
    }
    rc = test_el_dmr_with_vocoder();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: el+dmr valid failed (%d)\n", rc);
        return 3;
    }
    rc = test_reject_single_peer();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: single peer reject failed (%d)\n", rc);
        return 4;
    }
    rc = test_reject_el_without_vocoder();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: el without vocoder reject failed (%d)\n", rc);
        return 5;
    }
    rc = test_reject_vocoder_section();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: [vocoder] section reject failed (%d)\n", rc);
        return 6;
    }
    rc = test_reject_vocoder_on_dmr_peer();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: vocoder on dmr reject failed (%d)\n", rc);
        return 7;
    }
    rc = test_log_handlers_parsing();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: log handlers parsing failed (%d)\n", rc);
        return 8;
    }
    rc = test_log_handlers_null();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: log handlers null failed (%d)\n", rc);
        return 9;
    }
    rc = test_dmr_block_private_default_and_override();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: dmr block_private failed (%d)\n", rc);
        return 10;
    }
    rc = test_alsa_peer();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: alsa peer failed (%d)\n", rc);
        return 11;
    }
    rc = test_reject_alsa_without_devices();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: alsa without devices reject failed (%d)\n", rc);
        return 12;
    }
    rc = test_reject_alsa_without_vocoder();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: alsa without vocoder reject failed (%d)\n", rc);
        return 13;
    }
    rc = test_keys_before_type();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: keys before type failed (%d)\n", rc);
        return 14;
    }
    rc = test_reject_conflicting_types();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: conflicting types reject failed (%d)\n", rc);
        return 15;
    }

    rc = test_vocoder_backend();
    if (rc != 0) {
        fprintf(stderr, "test_config_peers: vocoder_backend failed (%d)\n", rc);
        return 16;
    }

    printf("test_config_peers: ok\n");
    return 0;
}
