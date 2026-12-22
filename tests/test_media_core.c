/*
 * Unit checks for media_core stub (Fase 1: contracts, no session logic yet).
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <poll.h>

#include "aliases.h"
#include "media/bridge_util.h"
#include "media/core.h"
#include "media/core_pcm_bridge.h"
#include "media/core_relay.h"
#include "media/core_ysf_dmr.h"
#include "media/peer_bus.h"
#include "media/router.h"
#include "session/dmr_tx.h"
#include "session/dmr_wire.h"
#include "ysf_fich.h"
#include "peer_ysf.h"
#include "session/ysf_tx.h"
#include "adapters/ysf.h"

static void test_init_defaults(void)
{
    media_core_t core;

    media_core_init(&core);
    assert(core.leg_ysf_dmr.phase == MEDIA_CALL_IDLE);
    assert(core.dmr_slot_bit == 0x80);
}

static void test_ingress_drops_when_blocked(void)
{
    media_core_t core;
    media_router_t r;
    media_bus_frame_t frame;
    int dmr, ysf;

    media_router_init(&r);
    dmr = media_router_add_peer(&r, MEDIA_PEER_DMR);
    ysf = media_router_add_peer(&r, MEDIA_PEER_YSF);

    media_core_init(&core);
    media_core_bind(&core, &r, NULL, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_VOICE;
    frame.codec = CODEC_DMR_AMBE;

    /* dmr becomes active ingress; ysf must be blocked until dmr releases it. */
    media_router_ingress_begin(&r, dmr);
    assert(media_router_ingress_allowed(&r, ysf) == 0);
    media_core_ingress(&core, ysf, &frame); /* must not assert / must be a no-op */
    assert(media_router_ingress_allowed(&r, dmr) == 1);

    media_router_ingress_end(&r, dmr);
    assert(media_router_ingress_allowed(&r, ysf) == 1);
}

static void setup_ysf_dmr_bus(media_peer_bus_t *bus, media_router_t *r, int dmr_id, int ysf_id)
{
    memset(bus, 0, sizeof(*bus));
    bus->router = r;
    bus->n_slots = 2;

    bus->slots[0].router_id = dmr_id;
    bus->slots[0].kind = MEDIA_PEER_DMR;
    bus->slots[0].open = 1;
    bus->slots[0].u.dmr.sock = -1;
    bus->slots[0].u.dmr.dmrid = 7141001;
    bus->slots[0].u.dmr.tg = 7141;
    memset(bus->slots[0].u.dmr.callsign, ' ', sizeof(bus->slots[0].u.dmr.callsign));

    bus->slots[1].router_id = ysf_id;
    bus->slots[1].kind = MEDIA_PEER_YSF;
    bus->slots[1].open = 1;
    bus->slots[1].u.ysf.sock = -1;
    memset(bus->slots[1].u.ysf.callsign, ' ', sizeof(bus->slots[1].u.ysf.callsign));
}

/* DMR call-begin must take router ingress and carry stream_id/seq from the
 * frame into core state (media/core_ysf_dmr.c: core_begin_dmr_to_ysf). */
static void test_dmr_call_begin_takes_ingress(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int dmr_id, ysf_id;

    media_router_init(&r);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    ysf_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
    setup_ysf_dmr_bus(&bus, &r, dmr_id, ysf_id);

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_DMR_AMBE;
    frame.meta.stream_id = 42;
    frame.meta.talker_id = 7141001;
    frame.wire_seq = 5;
    memset(frame.meta.netcall.net_src, ' ', 10);
    memcpy(frame.meta.netcall.net_src, "TESTCALL", 8);

    media_core_ingress(&core, dmr_id, &frame);

    assert(core.leg_ysf_dmr.phase == MEDIA_CALL_TX_TO_PEER);
    assert(media_router_active_ingress(&r) == dmr_id);
    assert(core.leg_ysf_dmr.call.stream_id == 42);
    assert(core.leg_ysf_dmr.dmr_seq == 5);
    assert(core.leg_ysf_dmr.call.talker_id == 7141001);
}

/*
 * Faithful bug-for-bug parity with bridge.c: both directions share a single
 * call phase (like adn_bridge_t.call_active), so a YSF call-begin while a DMR
 * call is already active does NOT reset/steal — it is treated as a
 * continuation (feeds modeconv_put_ysf_header, does not touch router state).
 * This is v0.3.1's actual behaviour, not a design choice of this refactor —
 * see docs-priv/media-bus-dumb-modes-plan.md correction #4 / risk table.
 */
static void test_shared_phase_no_cross_peer_preempt(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int dmr_id, ysf_id;

    media_router_init(&r);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    ysf_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
    setup_ysf_dmr_bus(&bus, &r, dmr_id, ysf_id);

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_DMR_AMBE;
    frame.meta.stream_id = 1;
    frame.meta.talker_id = 7141001;
    media_core_ingress(&core, dmr_id, &frame);
    assert(media_router_active_ingress(&r) == dmr_id);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_YSF_AMBE;
    frame.meta.talker_id = 99;
    media_core_ingress(&core, ysf_id, &frame);

    /* Router ingress untouched — DMR is still the "active" peer of record. */
    assert(media_router_active_ingress(&r) == dmr_id);
    assert(core.leg_ysf_dmr.phase == MEDIA_CALL_TX_TO_PEER);
}

/* DMR call-begin in an EL<->DMR layout must take RX_FROM_PEER phase (the
 * "peer -> EL" leg) — media/core_echolink.c: core_el_dmr_ingress_dmr. */
static void test_el_dmr_call_begin_takes_rx_phase(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int el_id, dmr_id;

    media_router_init(&r);
    el_id = media_router_add_peer(&r, MEDIA_PEER_ECHOLINK);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    bus.slots[0].router_id = el_id;
    bus.slots[0].kind = MEDIA_PEER_ECHOLINK;
    bus.slots[0].open = 1;
    bus.slots[1].router_id = dmr_id;
    bus.slots[1].kind = MEDIA_PEER_DMR;
    bus.slots[1].open = 1;
    bus.slots[1].u.dmr.sock = -1;
    bus.slots[1].u.dmr.dmrid = 7141001;
    bus.slots[1].u.dmr.tg = 7141;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_DMR_AMBE;
    frame.meta.stream_id = 7;

    media_core_ingress(&core, dmr_id, &frame);

    assert(bus.slots[0].pcm_rx.phase == MEDIA_CALL_RX_FROM_PEER);
    assert(bus.slots[0].pcm_rx.rx_src_kind == MEDIA_PEER_DMR);
    assert(bus.slots[0].pcm_rx.rx_stream_id == 7);
    assert(media_router_active_ingress(&r) == dmr_id);
}

/* Same as above but for ALSA — proves the generic media/core_pcm_bridge.c
 * engine (built for EchoLink, extended to ALSA) handles a second PCM-native
 * kind identically, via the same dispatch path in media_core_ingress. */
static void test_alsa_dmr_call_begin_takes_rx_phase(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int alsa_id, dmr_id;

    media_router_init(&r);
    alsa_id = media_router_add_peer(&r, MEDIA_PEER_ALSA);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    bus.slots[0].router_id = alsa_id;
    bus.slots[0].kind = MEDIA_PEER_ALSA;
    bus.slots[0].open = 1;
    bus.slots[1].router_id = dmr_id;
    bus.slots[1].kind = MEDIA_PEER_DMR;
    bus.slots[1].open = 1;
    bus.slots[1].u.dmr.sock = -1;
    bus.slots[1].u.dmr.dmrid = 7141001;
    bus.slots[1].u.dmr.tg = 7141;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_DMR_AMBE;
    frame.meta.stream_id = 9;

    media_core_ingress(&core, dmr_id, &frame);

    assert(bus.slots[0].pcm_rx.phase == MEDIA_CALL_RX_FROM_PEER);
    assert(bus.slots[0].pcm_rx.rx_src_kind == MEDIA_PEER_DMR);
    assert(bus.slots[0].pcm_rx.rx_stream_id == 9);
    assert(media_router_active_ingress(&r) == dmr_id);
}

/* The actual point of moving PCM-peer session state off media_core_t and
 * onto each peer's own media_peer_slot_t (see media/pcm_leg.h): EchoLink
 * AND ALSA both enabled at once must each independently take RX_FROM_PEER
 * from the SAME DMR call-begin frame, with their own stream id / phase,
 * neither one clobbering the other -- the Fase 7 lesson, now verified
 * across two different PCM-native peer KINDS sharing one generic engine
 * (not just two instances of the same kind). */
static void test_el_and_alsa_both_rx_independently_from_same_dmr_call(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int el_id, alsa_id, dmr_id;

    media_router_init(&r);
    el_id = media_router_add_peer(&r, MEDIA_PEER_ECHOLINK);
    alsa_id = media_router_add_peer(&r, MEDIA_PEER_ALSA);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 3;
    bus.slots[0].router_id = el_id;
    bus.slots[0].kind = MEDIA_PEER_ECHOLINK;
    bus.slots[0].open = 1;
    bus.slots[1].router_id = alsa_id;
    bus.slots[1].kind = MEDIA_PEER_ALSA;
    bus.slots[1].open = 1;
    bus.slots[2].router_id = dmr_id;
    bus.slots[2].kind = MEDIA_PEER_DMR;
    bus.slots[2].open = 1;
    bus.slots[2].u.dmr.sock = -1;
    bus.slots[2].u.dmr.dmrid = 7141001;
    bus.slots[2].u.dmr.tg = 7141;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_DMR_AMBE;
    frame.meta.stream_id = 21;

    media_core_ingress(&core, dmr_id, &frame);

    assert(bus.slots[0].pcm_rx.phase == MEDIA_CALL_RX_FROM_PEER);
    assert(bus.slots[0].pcm_rx.rx_src_kind == MEDIA_PEER_DMR);
    assert(bus.slots[0].pcm_rx.rx_stream_id == 21);
    assert(bus.slots[1].pcm_rx.phase == MEDIA_CALL_RX_FROM_PEER);
    assert(bus.slots[1].pcm_rx.rx_src_kind == MEDIA_PEER_DMR);
    assert(bus.slots[1].pcm_rx.rx_stream_id == 21);
    assert(media_router_active_ingress(&r) == dmr_id);

    /* CALL_END must independently release each peer's own leg without
     * touching the other's, and without releasing the (shared) router lock
     * twice in a way that would corrupt state for a third peer. */
    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_END;
    frame.codec = CODEC_DMR_AMBE;
    media_core_ingress(&core, dmr_id, &frame);

    assert(bus.slots[0].pcm_rx.phase == MEDIA_CALL_IDLE);
    assert(bus.slots[1].pcm_rx.phase == MEDIA_CALL_IDLE);
    assert(media_router_active_ingress(&r) == -1);
}

/* A connect-PTT burst on a DMR slot must pause EL->DMR AMBE encoding too
 * (core_el_process_el_audio), not just the ModeConv drain
 * (core_el_dmr_pace_tx) — otherwise core->mc_el_dmr's ring buffer fills while
 * draining is paused, desyncing ModeConv's internal frame counter from the
 * buffer's real contents (a real bug hit in production, inherited unchanged
 * from v0.3.1's bridge_el.c: the capture path lacked this gate that pace_tx
 * always had). */
static void test_el_dmr_process_el_audio_pauses_during_connect_ptt(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_codec_plan_t plan;
    media_peer_slot_t *dmr_slot;
    int el_id, dmr_id;
    int i;

    media_router_init(&r);
    el_id = media_router_add_peer(&r, MEDIA_PEER_ECHOLINK);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    media_codec_plan_build(&r, &plan);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    bus.slots[0].router_id = el_id;
    bus.slots[0].kind = MEDIA_PEER_ECHOLINK;
    bus.slots[0].open = 1;
    bus.slots[1].router_id = dmr_id;
    bus.slots[1].kind = MEDIA_PEER_DMR;
    bus.slots[1].open = 1;
    bus.slots[1].u.dmr.sock = -1;
    bus.slots[1].u.dmr.dmrid = 7141001;
    bus.slots[1].u.dmr.tg = 7141;
    bus.slots[1].u.dmr.status = PEER_DMR_CONNECTED;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, &plan, NULL);
    assert(plan.needs_vocoder == 1); /* EL+DMR always needs the PCM hub */

    /* Pretend 160 samples of EL RTP audio already arrived. */
    for (i = 0; i < 160; i++)
        bus.slots[0].u.el.pcm_in[i] = 100;
    bus.slots[0].u.el.pcm_in_count = 160;

    dmr_slot = media_peer_bus_slot_mut(&bus, dmr_id);
    dmr_slot->cp_active = 1; /* connect-PTT burst in progress on this DMR peer */

    core_pcm_bridge_poll(&core, MEDIA_PEER_ECHOLINK);

    /* Paused: nothing drained from EL's own jitter buffer. */
    assert(bus.slots[0].u.el.pcm_in_count == 160);
}

/* YSF call-begin in an EL<->YSF layout must take RX_FROM_PEER phase —
 * media/core_echolink.c: core_el_ysf_ingress_ysf. */
static void test_el_ysf_call_begin_takes_rx_phase(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int el_id, ysf_id;

    media_router_init(&r);
    el_id = media_router_add_peer(&r, MEDIA_PEER_ECHOLINK);
    ysf_id = media_router_add_peer(&r, MEDIA_PEER_YSF);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    bus.slots[0].router_id = el_id;
    bus.slots[0].kind = MEDIA_PEER_ECHOLINK;
    bus.slots[0].open = 1;
    bus.slots[1].router_id = ysf_id;
    bus.slots[1].kind = MEDIA_PEER_YSF;
    bus.slots[1].open = 1;
    bus.slots[1].u.ysf.sock = -1;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_YSF_AMBE;
    memset(frame.meta.netcall.net_src, ' ', 10);
    memcpy(frame.meta.netcall.net_src, "N0CALL", 6);

    media_core_ingress(&core, ysf_id, &frame);

    assert(bus.slots[0].pcm_rx.phase == MEDIA_CALL_RX_FROM_PEER);
    assert(bus.slots[0].pcm_rx.rx_src_kind == MEDIA_PEER_YSF);
    assert(media_router_active_ingress(&r) == ysf_id);
    assert(memcmp(bus.slots[0].pcm_rx.call.netcall.net_src, "N0CALL", 6) == 0);
}

/* Same as above but for ALSA<->YSF -- media/core_pcm_bridge.c's
 * core_pcm_bridge_ingress_ysf is the exact same function EchoLink uses
 * (parameterized by kind), so this proves the YSF direction generalized
 * correctly too, not just the DMR direction. */
static void test_alsa_ysf_call_begin_takes_rx_phase(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int alsa_id, ysf_id;

    media_router_init(&r);
    alsa_id = media_router_add_peer(&r, MEDIA_PEER_ALSA);
    ysf_id = media_router_add_peer(&r, MEDIA_PEER_YSF);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    bus.slots[0].router_id = alsa_id;
    bus.slots[0].kind = MEDIA_PEER_ALSA;
    bus.slots[0].open = 1;
    bus.slots[1].router_id = ysf_id;
    bus.slots[1].kind = MEDIA_PEER_YSF;
    bus.slots[1].open = 1;
    bus.slots[1].u.ysf.sock = -1;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_YSF_AMBE;
    memset(frame.meta.netcall.net_src, ' ', 10);
    memcpy(frame.meta.netcall.net_src, "N0CALL", 6);

    media_core_ingress(&core, ysf_id, &frame);

    assert(bus.slots[0].pcm_rx.phase == MEDIA_CALL_RX_FROM_PEER);
    assert(bus.slots[0].pcm_rx.rx_src_kind == MEDIA_PEER_YSF);
    assert(media_router_active_ingress(&r) == ysf_id);
    assert(memcmp(bus.slots[0].pcm_rx.call.netcall.net_src, "N0CALL", 6) == 0);
}

/* Fase 5: fan-out to >1 DMR destination must give each connection its own
 * seq/stream, not one shared across all of them (media_peer_slot_t.dmr_tx_*,
 * reset by core_reset_dmr_tx_slots in core_ysf_dmr.c/core_echolink.c). */
static void test_multi_dmr_fanout_gets_distinct_tx_state(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int ysf_id, dmr1_id, dmr2_id;
    media_peer_slot_t *s1, *s2;

    media_router_init(&r);
    ysf_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
    dmr1_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    dmr2_id = media_router_add_peer(&r, MEDIA_PEER_DMR);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 3;
    bus.slots[0].router_id = ysf_id;
    bus.slots[0].kind = MEDIA_PEER_YSF;
    bus.slots[0].open = 1;
    bus.slots[0].u.ysf.sock = -1;
    bus.slots[1].router_id = dmr1_id;
    bus.slots[1].kind = MEDIA_PEER_DMR;
    bus.slots[1].open = 1;
    bus.slots[1].u.dmr.sock = -1;
    bus.slots[1].u.dmr.dmrid = 7141001;
    bus.slots[1].u.dmr.tg = 7141;
    bus.slots[2].router_id = dmr2_id;
    bus.slots[2].kind = MEDIA_PEER_DMR;
    bus.slots[2].open = 1;
    bus.slots[2].u.dmr.sock = -1;
    bus.slots[2].u.dmr.dmrid = 7141002;
    bus.slots[2].u.dmr.tg = 7142;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_YSF_AMBE;
    frame.meta.talker_id = 7141001;
    memset(frame.meta.netcall.net_src, ' ', 10);
    memcpy(frame.meta.netcall.net_src, "TESTCALL", 8);

    media_core_ingress(&core, ysf_id, &frame);

    s1 = media_peer_bus_slot_mut(&bus, dmr1_id);
    s2 = media_peer_bus_slot_mut(&bus, dmr2_id);
    assert(s1 && s2);
    assert(s1->dmr_tx_seq == 0 && s2->dmr_tx_seq == 0);
    assert(s1->dmr_tx_stream_id != 0 && s2->dmr_tx_stream_id != 0);
    /* Each destination gets its own bridge_new_stream_id() call — sharing
     * one field across destinations is exactly the bug Fase 5 fixes. */
    assert(s1->dmr_tx_stream_id != s2->dmr_tx_stream_id);
}

/* Fase 7: pure same-kind relay (the "diagonal") — 2 DMR peers, no YSF/EL at
 * all. Config validation used to reject this outright ("unsupported peer
 * mix"); media/core_relay.c now relays it wire-only. Relay never touches
 * core.leg_*.phase (see media/core_relay.c) — only the router's shared
 * active_ingress marks who's on the air. */
static void test_dmr_relay_two_peers(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int dmr1_id, dmr2_id;
    media_peer_slot_t *s2;

    media_router_init(&r);
    dmr1_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    dmr2_id = media_router_add_peer(&r, MEDIA_PEER_DMR);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    bus.slots[0].router_id = dmr1_id;
    bus.slots[0].kind = MEDIA_PEER_DMR;
    bus.slots[0].open = 1;
    bus.slots[0].u.dmr.sock = -1;
    bus.slots[0].u.dmr.dmrid = 7141001;
    bus.slots[0].u.dmr.tg = 7141;
    bus.slots[1].router_id = dmr2_id;
    bus.slots[1].kind = MEDIA_PEER_DMR;
    bus.slots[1].open = 1;
    bus.slots[1].u.dmr.sock = -1;
    bus.slots[1].u.dmr.dmrid = 7141002;
    bus.slots[1].u.dmr.tg = 7142;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_DMR_AMBE;
    frame.meta.talker_id = 7141001;

    media_core_ingress(&core, dmr1_id, &frame);

    assert(media_router_active_ingress(&r) == dmr1_id);
    /* Relay is phase-less by design — the unrelated DMR<->YSF direct leg
     * isn't touched (there's no EchoLink/ALSA peer in this bus at all, so
     * there's no PCM leg-state to check here). */
    assert(core.leg_ysf_dmr.phase == MEDIA_CALL_IDLE);
    s2 = media_peer_bus_slot_mut(&bus, dmr2_id);
    assert(s2 && s2->dmr_tx_stream_id != 0);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_END;
    frame.codec = CODEC_DMR_AMBE;
    frame.meta.talker_id = 7141001;
    media_core_ingress(&core, dmr1_id, &frame);

    assert(media_router_active_ingress(&r) == -1);
}

/* Fase 7: a 3+-kind bus can fire relay, direct (ModeConv) and pcm (vocoder)
 * for the same source frame at once — verifies the independent leg-state
 * split (media_leg_ysf_dmr_t/media_leg_el_t) actually prevents the two
 * cross-kind pathways from clobbering each other's phase. */
static void test_three_kind_bus_relay_direct_pcm_concurrent(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int dmr1_id, dmr2_id, ysf_id, el_id;
    media_peer_slot_t *s2;

    media_router_init(&r);
    dmr1_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    dmr2_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    ysf_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
    el_id = media_router_add_peer(&r, MEDIA_PEER_ECHOLINK);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 4;
    bus.slots[0].router_id = dmr1_id;
    bus.slots[0].kind = MEDIA_PEER_DMR;
    bus.slots[0].open = 1;
    bus.slots[0].u.dmr.sock = -1;
    bus.slots[0].u.dmr.dmrid = 7141001;
    bus.slots[0].u.dmr.tg = 7141;
    bus.slots[1].router_id = dmr2_id;
    bus.slots[1].kind = MEDIA_PEER_DMR;
    bus.slots[1].open = 1;
    bus.slots[1].u.dmr.sock = -1;
    bus.slots[1].u.dmr.dmrid = 7141002;
    bus.slots[1].u.dmr.tg = 7142;
    bus.slots[2].router_id = ysf_id;
    bus.slots[2].kind = MEDIA_PEER_YSF;
    bus.slots[2].open = 1;
    bus.slots[2].u.ysf.sock = -1;
    bus.slots[3].router_id = el_id;
    bus.slots[3].kind = MEDIA_PEER_ECHOLINK;
    bus.slots[3].open = 1;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_DMR_AMBE;
    frame.meta.stream_id = 55;
    frame.meta.talker_id = 7141001;

    media_core_ingress(&core, dmr1_id, &frame);

    assert(media_router_active_ingress(&r) == dmr1_id);
    /* direct (DMR->YSF via ModeConv) fired */
    assert(core.leg_ysf_dmr.phase == MEDIA_CALL_TX_TO_PEER);
    /* pcm (DMR->EL via vocoder) fired too, same frame — this is exactly the
     * case that used to corrupt when both legs shared one phase field. */
    assert(bus.slots[3].pcm_rx.phase == MEDIA_CALL_RX_FROM_PEER);
    assert(bus.slots[3].pcm_rx.rx_src_kind == MEDIA_PEER_DMR);
    /* relay (DMR->DMR) fired as well: dmr2's per-slot TX state was reset. */
    s2 = media_peer_bus_slot_mut(&bus, dmr2_id);
    assert(s2 && s2->dmr_tx_stream_id != 0);
}

static void rewind_ms(struct timespec *ts, long ms)
{
    ts->tv_sec -= ms / 1000;
    ts->tv_nsec -= (ms % 1000) * 1000000L;
    if (ts->tv_nsec < 0) {
        ts->tv_nsec += 1000000000L;
        ts->tv_sec -= 1;
    }
}

static int recv_nb(int fd, uint8_t *buf, size_t cap, int timeout_ms)
{
    struct pollfd pfd;

    pfd.fd = fd; pfd.events = POLLIN; pfd.revents = 0;
    if (poll(&pfd, 1, timeout_ms) <= 0)
        return -1;
    return (int)recv(fd, buf, cap, 0);
}

/* Discard any packets already queued (e.g. a just-finished PTT's trailing
 * VTERM) so a later "nothing sent" check isn't fooled by a stale read. */
static void drain_all(int fd)
{
    uint8_t buf[64];

    while (recv_nb(fd, buf, sizeof(buf), 0) >= 0)
        ;
}

/* Fase 8: EchoLink mic audio must reach a DMR peer AND a YSF peer
 * concurrently in a DMR+YSF+EchoLink bus. Before this fix, both pathways
 * drained the same PCM ring buffer AND shared one modeconv instance
 * (core->mc_el) plus one phase field -- whichever ran first (always DMR,
 * by call order) silently starved/clobbered the other every tick. No real
 * vocoder runs in this test binary, so this bypasses the capture stage and
 * queues AMBE directly into each pathway's own modeconv instance, exactly
 * what core_el_process_el_audio would have done, then verifies one
 * core_el_tick drains BOTH to real wire bytes on independent sockets. */
static void test_el_tx_fanout_dmr_and_ysf_concurrent(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_peer_slot_t *dmr_slot, *ysf_slot;
    int el_id, dmr_id, ysf_id, n;
    int fake_dmr_fd, fake_ysf_fd;
    struct sockaddr_in dmr_addr, ysf_addr;
    socklen_t alen;
    uint8_t buf[160];
    uint8_t ambe[7];

    memset(ambe, 0x42, sizeof(ambe));

    fake_dmr_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fake_dmr_fd >= 0);
    memset(&dmr_addr, 0, sizeof(dmr_addr));
    dmr_addr.sin_family = AF_INET;
    dmr_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fake_dmr_fd, (struct sockaddr *)&dmr_addr, sizeof(dmr_addr)) == 0);
    alen = sizeof(dmr_addr);
    assert(getsockname(fake_dmr_fd, (struct sockaddr *)&dmr_addr, &alen) == 0);

    fake_ysf_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fake_ysf_fd >= 0);
    memset(&ysf_addr, 0, sizeof(ysf_addr));
    ysf_addr.sin_family = AF_INET;
    ysf_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fake_ysf_fd, (struct sockaddr *)&ysf_addr, sizeof(ysf_addr)) == 0);
    alen = sizeof(ysf_addr);
    assert(getsockname(fake_ysf_fd, (struct sockaddr *)&ysf_addr, &alen) == 0);

    media_router_init(&r);
    el_id = media_router_add_peer(&r, MEDIA_PEER_ECHOLINK);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    ysf_id = media_router_add_peer(&r, MEDIA_PEER_YSF);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 3;
    bus.slots[0].router_id = el_id;
    bus.slots[0].kind = MEDIA_PEER_ECHOLINK;
    bus.slots[0].open = 1;

    dmr_slot = &bus.slots[1];
    dmr_slot->router_id = dmr_id;
    dmr_slot->kind = MEDIA_PEER_DMR;
    dmr_slot->open = 1;
    dmr_slot->u.dmr.sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dmr_slot->u.dmr.sock >= 0);
    dmr_slot->u.dmr.dmrid = 7141001;
    dmr_slot->u.dmr.tg = 7141;
    dmr_slot->u.dmr.peer.sin_family = AF_INET;
    dmr_slot->u.dmr.peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dmr_slot->u.dmr.peer.sin_port = dmr_addr.sin_port;
    dmr_slot->u.dmr.status = PEER_DMR_CONNECTED;

    ysf_slot = &bus.slots[2];
    ysf_slot->router_id = ysf_id;
    ysf_slot->kind = MEDIA_PEER_YSF;
    ysf_slot->open = 1;
    ysf_slot->u.ysf.sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(ysf_slot->u.ysf.sock >= 0);
    memset(ysf_slot->u.ysf.callsign, ' ', sizeof(ysf_slot->u.ysf.callsign));
    ysf_slot->u.ysf.peer.sin_family = AF_INET;
    ysf_slot->u.ysf.peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ysf_slot->u.ysf.peer.sin_port = ysf_addr.sin_port;

    /* This test hand-builds the bus (no media_peer_bus_open_all), so the
     * per-slot ModeConv instances that bus_open_slot() would normally create
     * (media/peer_bus.c) need to be created here too. */
    bus.slots[0].pcm_mc_dmr = modeconv_create();
    bus.slots[0].pcm_mc_ysf = modeconv_create();

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);
    /* The split that fixes the starvation bug: two genuinely separate
     * modeconv instances, not one shared between DMR-TX and YSF-TX. */
    assert(bus.slots[0].pcm_mc_dmr != NULL && bus.slots[0].pcm_mc_ysf != NULL
           && bus.slots[0].pcm_mc_dmr != bus.slots[0].pcm_mc_ysf);
    clock_gettime(CLOCK_MONOTONIC, &bus.slots[0].pcm_capture.last_speech);

    /* Simulate what core_pcm_bridge_poll would have done once each pathway
     * is already mid-call: queue AMBE directly, bypassing the vocoder (none
     * running in this test binary). */
    bus.slots[0].pcm_tx_dmr.phase = MEDIA_CALL_TX_TO_PEER;
    bus.slots[0].pcm_tx_dmr.call.talker_id = 7300391;
    memcpy(bus.slots[0].pcm_tx_dmr.call.netcall.net_src, "TESTCALL  ", 10);
    modeconv_reset(bus.slots[0].pcm_mc_dmr);
    modeconv_put_ambe7(bus.slots[0].pcm_mc_dmr, ambe);
    modeconv_put_ambe7(bus.slots[0].pcm_mc_dmr, ambe);
    modeconv_put_ambe7(bus.slots[0].pcm_mc_dmr, ambe);

    bus.slots[0].pcm_tx_ysf.phase = MEDIA_CALL_TX_TO_PEER;
    memcpy(bus.slots[0].pcm_tx_ysf.call.netcall.net_src, "TESTCALL  ", 10);
    modeconv_reset(bus.slots[0].pcm_mc_ysf);
    modeconv_put_dmr_header(bus.slots[0].pcm_mc_ysf);

    /* A real call-begin always takes router ingress alongside setting phase
     * (core_router_take_kind_slot in media/core_pcm_bridge.c) -- do the same
     * here, or the generic connect-PTT gate (which checks
     * media_router_active_ingress, not any one slot's phase, so 2+ PCM
     * peers can't each fool it into firing) would see nobody's on the air
     * and spuriously start a connect-PTT burst on top of this simulated call. */
    media_router_ingress_begin(&r, el_id);

    core_pcm_bridge_tick(&core, MEDIA_PEER_ECHOLINK);

    n = recv_nb(fake_dmr_fd, buf, sizeof(buf), 200);
    assert(n == 55 && memcmp(buf, "DMRD", 4) == 0);

    n = recv_nb(fake_ysf_fd, buf, sizeof(buf), 200);
    assert(n == 155 && memcmp(buf, "YSFD", 4) == 0);

    close(dmr_slot->u.dmr.sock);
    close(ysf_slot->u.ysf.sock);
    close(fake_dmr_fd);
    close(fake_ysf_fd);
}

/* A destination's embedded LC (encoded on n=0, read back on n=1..5 across
 * separate dmr_tx_send() calls) must not change depending on what other
 * destinations' calls run in between. */
static void test_dmr_tx_embedded_lc_independent_per_destination(void)
{
    peer_dmr_t dmrA, dmrB;
    dmr_tx_args_t argsA, argsB;
    uint8_t seqA, seqB;
    struct timespec last_txA, last_txB;
    bool emb_rawA[128], emb_rawB[128];
    int fake_fdA, fake_fdB;
    struct sockaddr_in addrA, addrB;
    socklen_t alen;
    uint8_t bufA[64], bufB[64], buf_isolated[64];
    uint8_t voice[33];

    fake_fdA = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fake_fdA >= 0);
    memset(&addrA, 0, sizeof(addrA));
    addrA.sin_family = AF_INET;
    addrA.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fake_fdA, (struct sockaddr *)&addrA, sizeof(addrA)) == 0);
    alen = sizeof(addrA);
    assert(getsockname(fake_fdA, (struct sockaddr *)&addrA, &alen) == 0);

    fake_fdB = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fake_fdB >= 0);
    memset(&addrB, 0, sizeof(addrB));
    addrB.sin_family = AF_INET;
    addrB.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fake_fdB, (struct sockaddr *)&addrB, sizeof(addrB)) == 0);
    alen = sizeof(addrB);
    assert(getsockname(fake_fdB, (struct sockaddr *)&addrB, &alen) == 0);

    memset(&dmrA, 0, sizeof(dmrA));
    dmrA.sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dmrA.sock >= 0);
    dmrA.status = PEER_DMR_CONNECTED;
    dmrA.peer.sin_family = AF_INET;
    dmrA.peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dmrA.peer.sin_port = addrA.sin_port;

    memset(&dmrB, 0, sizeof(dmrB));
    dmrB.sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dmrB.sock >= 0);
    dmrB.status = PEER_DMR_CONNECTED;
    dmrB.peer.sin_family = AF_INET;
    dmrB.peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dmrB.peer.sin_port = addrB.sin_port;

    memset(&last_txA, 0, sizeof(last_txA));
    memset(&last_txB, 0, sizeof(last_txB));
    memset(voice, 0x55, sizeof(voice));
    seqA = seqB = 0;
    memset(emb_rawA, 0, sizeof(emb_rawA));
    memset(emb_rawB, 0, sizeof(emb_rawB));

    argsA = (dmr_tx_args_t){ .peer = &dmrA, .bridge_dmrid = 3000001, .talker_rf_id = 7300391,
                             .tx_tg = 100, .seq = &seqA, .stream_id = 111, .last_tx = &last_txA,
                             .emb_raw = emb_rawA };
    argsB = (dmr_tx_args_t){ .peer = &dmrB, .bridge_dmrid = 3000002, .talker_rf_id = 7300391,
                             .tx_tg = 200, .seq = &seqB, .stream_id = 222, .last_tx = &last_txB,
                             .emb_raw = emb_rawB };

    /* Interleaved: A's n=0, B's n=0, then A's n=1, then B's n=1. */
    dmr_tx_send(&argsA, (uint8_t)(DMRD_FT_VOICE_SYNC << 4), voice);
    assert(recv_nb(fake_fdA, bufA, sizeof(bufA), 200) == 55);
    dmr_tx_send(&argsB, (uint8_t)(DMRD_FT_VOICE_SYNC << 4), voice);
    assert(recv_nb(fake_fdB, bufB, sizeof(bufB), 200) == 55);

    dmr_tx_send(&argsA, 1, voice);
    assert(recv_nb(fake_fdA, bufA, sizeof(bufA), 200) == 55);
    dmr_tx_send(&argsB, 1, voice);
    assert(recv_nb(fake_fdB, bufB, sizeof(bufB), 200) == 55);

    /* Isolated: A alone, nothing else touches emb_rawA in between. */
    memset(emb_rawA, 0, sizeof(emb_rawA));
    seqA = 0;
    dmr_tx_send(&argsA, (uint8_t)(DMRD_FT_VOICE_SYNC << 4), voice);
    assert(recv_nb(fake_fdA, buf_isolated, sizeof(buf_isolated), 200) == 55);
    dmr_tx_send(&argsA, 1, voice);
    assert(recv_nb(fake_fdA, buf_isolated, sizeof(buf_isolated), 200) == 55);

    /* Embedded LC fragment: wire offset 34-38. */
    assert(memcmp(bufA + 34, buf_isolated + 34, 5) == 0);

    close(dmrA.sock);
    close(dmrB.sock);
    close(fake_fdA);
    close(fake_fdB);
}

/* connect-PTT sequence (media/core_ysf_dmr.c): on DMR connect, wait
 * CONNECT_PTT_START_DELAY_MS, PTT to TG 4000 as a PRIVATE call for
 * CONNECT_PTT_MS, wait CONNECT_PTT_GAP_MS, then PTT to the real TG as a
 * normal GROUP call for CONNECT_PTT_MS. Drives the state machine via real
 * loopback UDP so the actual wire bytes (dst id, private bit) are checked,
 * not just internal state -- timestamps are rewound instead of sleeping so
 * the test runs instantly despite the multi-second real delays involved. */
static void test_connect_ptt_sequence_timing_and_privacy(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_peer_slot_t *dmr_slot;
    int dmr_id, fake_master_fd, n;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    uint8_t buf[64];

    fake_master_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fake_master_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fake_master_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(fake_master_fd, (struct sockaddr *)&addr, &alen) == 0);

    media_router_init(&r);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 1;
    bus.slots[0].router_id = dmr_id;
    bus.slots[0].kind = MEDIA_PEER_DMR;
    bus.slots[0].open = 1;
    bus.slots[0].clear_dynamic_tg = 1;

    dmr_slot = &bus.slots[0];
    dmr_slot->u.dmr.sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dmr_slot->u.dmr.sock >= 0);
    dmr_slot->u.dmr.dmrid = 7141001;
    dmr_slot->u.dmr.tg = 7141;
    dmr_slot->u.dmr.peer.sin_family = AF_INET;
    dmr_slot->u.dmr.peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dmr_slot->u.dmr.peer.sin_port = addr.sin_port;
    dmr_slot->u.dmr.status = PEER_DMR_CONNECTED;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);
    core.leg_ysf_dmr.phase = MEDIA_CALL_IDLE;

    /* Rising edge -> phase 3 (initial 2s delay). Nothing sent yet. */
    core_ysf_dmr_poll_connect_ptt(&core);
    assert(dmr_slot->cp_active && dmr_slot->cp_phase == 3);
    assert(recv_nb(fake_master_fd, buf, sizeof(buf), 50) < 0);

    /* Past the 2s pre-delay -> arms the 4000 PTT (phase 0, not sent yet). */
    rewind_ms(&dmr_slot->cp_start, 2100);
    core_ysf_dmr_poll_connect_ptt(&core);
    assert(dmr_slot->cp_phase == 0);

    /* This tick sends the VHEAD bursts for the private PTT to 4000. */
    core_ysf_dmr_poll_connect_ptt(&core);
    assert(dmr_slot->cp_phase == 1);
    n = recv_nb(fake_master_fd, buf, sizeof(buf), 200);
    assert(n == 55 && memcmp(buf, "DMRD", 4) == 0);
    assert(buf[15] & DMRD_CALL_PRIVATE);
    assert(((buf[8] << 16) | (buf[9] << 8) | buf[10]) == 4000);

    /* Past the 500ms 4000 PTT -> finishes (VTERM) -> 4s gap (phase 2). */
    rewind_ms(&dmr_slot->cp_start, 600);
    rewind_ms(&core.leg_ysf_dmr.last_dmr_tx, 100);
    core_ysf_dmr_poll_connect_ptt(&core);
    assert(dmr_slot->cp_phase == 2 && dmr_slot->cp_clearing == 0);
    drain_all(fake_master_fd);

    /* Past the 4s gap -> arms the real-TG PTT (phase 0, not sent yet). */
    rewind_ms(&dmr_slot->cp_start, 4100);
    rewind_ms(&core.leg_ysf_dmr.last_dmr_tx, 100);
    core_ysf_dmr_poll_connect_ptt(&core);
    assert(dmr_slot->cp_phase == 0);

    /* This tick sends the VHEAD bursts for the real-TG PTT -- group call. */
    core_ysf_dmr_poll_connect_ptt(&core);
    n = recv_nb(fake_master_fd, buf, sizeof(buf), 200);
    assert(n == 55 && memcmp(buf, "DMRD", 4) == 0);
    assert(!(buf[15] & DMRD_CALL_PRIVATE));
    assert(((buf[8] << 16) | (buf[9] << 8) | buf[10]) == 7141);

    close(fake_master_fd);
    close(dmr_slot->u.dmr.sock);
}

/* media/core_pcm_bridge.c's OWN connect-PTT (core_pcm_dmr_poll_connect_ptt) is
 * a separate implementation from core_ysf_dmr.c's above (generalized across
 * any PCM-native peer kind, not tied to one). Regression test for a real bug
 * found in the field: the per-frame pacing gate was checking cp_start (when
 * the current phase BEGAN) instead of cp_last_tx (when a frame was ACTUALLY
 * last sent, restamped by dmr_tx_send() via media_peer_slot_t.cp_last_tx) --
 * once a phase had been active for >55ms, every single poll call (i.e. every
 * engine tick, with no real pacing) sent another frame, flooding the DMR
 * master with a burst instead of one frame per 55ms. This drives the poll
 * function repeatedly WITHOUT advancing time (simulating a tight engine
 * loop) and asserts only one frame comes out per real 55ms window. */
static void test_pcm_bridge_connect_ptt_paces_frames(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_peer_slot_t *dmr_slot;
    int dmr_id, fake_master_fd, n, i;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    uint8_t buf[64];

    fake_master_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fake_master_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fake_master_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(fake_master_fd, (struct sockaddr *)&addr, &alen) == 0);

    media_router_init(&r);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 1;
    bus.slots[0].router_id = dmr_id;
    bus.slots[0].kind = MEDIA_PEER_DMR;
    bus.slots[0].open = 1;
    bus.slots[0].clear_dynamic_tg = 0; /* skip the 4000-clear leg, get to phase 1 faster */

    dmr_slot = &bus.slots[0];
    dmr_slot->u.dmr.sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dmr_slot->u.dmr.sock >= 0);
    dmr_slot->u.dmr.dmrid = 7141001;
    dmr_slot->u.dmr.tg = 7141;
    dmr_slot->u.dmr.peer.sin_family = AF_INET;
    dmr_slot->u.dmr.peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dmr_slot->u.dmr.peer.sin_port = addr.sin_port;
    dmr_slot->u.dmr.status = PEER_DMR_CONNECTED;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    /* Rising edge -> phase 3 (initial delay). */
    core_pcm_bridge_tick(&core, MEDIA_PEER_ALSA);
    assert(dmr_slot->cp_active && dmr_slot->cp_phase == 3);

    /* Past the pre-delay -> arms the real-TG PTT (phase 0). */
    rewind_ms(&dmr_slot->cp_start, 2100);
    core_pcm_bridge_tick(&core, MEDIA_PEER_ALSA);
    assert(dmr_slot->cp_phase == 0);

    /* This tick sends the VHEAD and moves to phase 1 (active voice burst). */
    core_pcm_bridge_tick(&core, MEDIA_PEER_ALSA);
    assert(dmr_slot->cp_phase == 1);
    n = recv_nb(fake_master_fd, buf, sizeof(buf), 200);
    assert(n == 55 && memcmp(buf, "DMRD", 4) == 0);

    /* The regression: call the poll function several times in a row with NO
     * time advanced at all (as a busy engine loop would). With the bug
     * (gated on cp_start instead of cp_last_tx), each call sent another
     * frame immediately; with the fix, cp_last_tx was just stamped by the
     * VHEAD send above, so none of these should send anything more. */
    for (i = 0; i < 5; i++)
        core_pcm_bridge_tick(&core, MEDIA_PEER_ALSA);
    n = recv_nb(fake_master_fd, buf, sizeof(buf), 100);
    assert(n < 0); /* nothing arrived -- properly paced, not flooded */

    /* Only once DMR_FRAME_MS worth of (simulated) time has actually passed
     * does the next frame go out. */
    rewind_ms(&dmr_slot->cp_last_tx, 100);
    core_pcm_bridge_tick(&core, MEDIA_PEER_ALSA);
    n = recv_nb(fake_master_fd, buf, sizeof(buf), 200);
    assert(n == 55 && memcmp(buf, "DMRD", 4) == 0);

    close(fake_master_fd);
    close(dmr_slot->u.dmr.sock);
}

/* EchoLink audio stops for the whole PCM_HANG_MS tail of every call. If the DMR
 * stream stops with it, MMDVMHost fills the gap itself and reports it as packet
 * loss (e.g. "1.6 seconds, 23% packet loss" on a clean call). */
static void test_pcm_dmr_underrun_keeps_stream_going(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_peer_slot_t *el_slot, *dmr_slot;
    int el_id, dmr_id, fake_dmr_fd, n;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    uint8_t buf[64];

    fake_dmr_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fake_dmr_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fake_dmr_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(fake_dmr_fd, (struct sockaddr *)&addr, &alen) == 0);

    media_router_init(&r);
    el_id = media_router_add_peer(&r, MEDIA_PEER_ECHOLINK);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    el_slot = &bus.slots[0];
    el_slot->router_id = el_id;
    el_slot->kind = MEDIA_PEER_ECHOLINK;
    el_slot->open = 1;
    el_slot->pcm_mc_dmr = modeconv_create();

    dmr_slot = &bus.slots[1];
    dmr_slot->router_id = dmr_id;
    dmr_slot->kind = MEDIA_PEER_DMR;
    dmr_slot->open = 1;
    dmr_slot->u.dmr.sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dmr_slot->u.dmr.sock >= 0);
    dmr_slot->u.dmr.dmrid = 7141001;
    dmr_slot->u.dmr.tg = 7141;
    dmr_slot->u.dmr.peer.sin_family = AF_INET;
    dmr_slot->u.dmr.peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dmr_slot->u.dmr.peer.sin_port = addr.sin_port;
    dmr_slot->u.dmr.status = PEER_DMR_CONNECTED;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    /* Mid-call, still inside the hang window, with nothing left to send. */
    el_slot->pcm_tx_dmr.phase = MEDIA_CALL_TX_TO_PEER;
    el_slot->pcm_tx_dmr.call.talker_id = 7300391;
    el_slot->pcm_tx_dmr.voice_frames = 7;
    memcpy(el_slot->pcm_tx_dmr.call.netcall.net_src, "TESTCALL  ", 10);
    modeconv_reset(el_slot->pcm_mc_dmr);
    clock_gettime(CLOCK_MONOTONIC, &el_slot->pcm_capture.last_speech);
    media_router_ingress_begin(&r, el_id);

    /* A short underrun is ordinary EchoLink jitter: wait for the audio. */
    clock_gettime(CLOCK_MONOTONIC, &el_slot->pcm_tx_dmr.last_tx);
    rewind_ms(&el_slot->pcm_tx_dmr.last_tx, 100);
    rewind_ms(&el_slot->pcm_capture.last_speech, 100);
    core_pcm_bridge_tick(&core, MEDIA_PEER_ECHOLINK);
    assert(recv_nb(fake_dmr_fd, buf, sizeof(buf), 50) < 0);

    /* A long one must not reach the hotspot as a gap. */
    rewind_ms(&el_slot->pcm_capture.last_speech, 100);
    core_pcm_bridge_tick(&core, MEDIA_PEER_ECHOLINK);
    n = recv_nb(fake_dmr_fd, buf, sizeof(buf), 200);
    assert(n == 55 && memcmp(buf, "DMRD", 4) == 0);
    assert(buf[15] == (core.dmr_slot_bit | 1)); /* voice burst B: the A-F sequence carries on */
    assert(el_slot->pcm_tx_dmr.voice_frames == 8);

    /* And keep real-time cadence from then on, not one frame per fill window. */
    rewind_ms(&el_slot->pcm_tx_dmr.last_tx, 60);
    core_pcm_bridge_tick(&core, MEDIA_PEER_ECHOLINK);
    n = recv_nb(fake_dmr_fd, buf, sizeof(buf), 200);
    assert(n == 55 && buf[15] == (core.dmr_slot_bit | 2));

    close(dmr_slot->u.dmr.sock);
    close(fake_dmr_fd);
}

/* EchoLink audio arrives in real time. Frames paced "60 ms after the tick that sent
 * the last one" came out every ~63 ms, so a 2-minute over lost its last ~7 s. */
static void test_pcm_dmr_paces_from_the_schedule_not_the_tick(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_peer_slot_t *el_slot, *dmr_slot;
    int el_id, dmr_id, fake_dmr_fd, i;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    uint8_t buf[64];
    uint8_t ambe[7];

    memset(ambe, 0x42, sizeof(ambe));
    fake_dmr_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fake_dmr_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fake_dmr_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(fake_dmr_fd, (struct sockaddr *)&addr, &alen) == 0);

    media_router_init(&r);
    el_id = media_router_add_peer(&r, MEDIA_PEER_ECHOLINK);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    el_slot = &bus.slots[0];
    el_slot->router_id = el_id;
    el_slot->kind = MEDIA_PEER_ECHOLINK;
    el_slot->open = 1;
    el_slot->pcm_mc_dmr = modeconv_create();

    dmr_slot = &bus.slots[1];
    dmr_slot->router_id = dmr_id;
    dmr_slot->kind = MEDIA_PEER_DMR;
    dmr_slot->open = 1;
    dmr_slot->u.dmr.sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(dmr_slot->u.dmr.sock >= 0);
    dmr_slot->u.dmr.dmrid = 7141001;
    dmr_slot->u.dmr.tg = 7141;
    dmr_slot->u.dmr.peer.sin_family = AF_INET;
    dmr_slot->u.dmr.peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dmr_slot->u.dmr.peer.sin_port = addr.sin_port;
    dmr_slot->u.dmr.status = PEER_DMR_CONNECTED;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    el_slot->pcm_tx_dmr.phase = MEDIA_CALL_TX_TO_PEER;
    el_slot->pcm_tx_dmr.call.talker_id = 7300391;
    memcpy(el_slot->pcm_tx_dmr.call.netcall.net_src, "TESTCALL  ", 10);
    modeconv_reset(el_slot->pcm_mc_dmr);
    for (i = 0; i < 6; i++)
        modeconv_put_ambe7(el_slot->pcm_mc_dmr, ambe);
    clock_gettime(CLOCK_MONOTONIC, &el_slot->pcm_capture.last_speech);
    media_router_ingress_begin(&r, el_id);

    /* The previous frame was due 65 ms ago: this tick is 5 ms late. */
    clock_gettime(CLOCK_MONOTONIC, &el_slot->pcm_tx_dmr.last_tx);
    rewind_ms(&el_slot->pcm_tx_dmr.last_tx, 65);
    core_pcm_bridge_tick(&core, MEDIA_PEER_ECHOLINK);
    assert(recv_nb(fake_dmr_fd, buf, sizeof(buf), 200) == 55);
    /* So the next one is due 55 ms from now, not 60. */
    assert(bridge_ms_since(&el_slot->pcm_tx_dmr.last_tx) >= 4);

    /* Far behind (an underrun): restart from now, no burst to catch up. */
    rewind_ms(&el_slot->pcm_tx_dmr.last_tx, 300);
    core_pcm_bridge_tick(&core, MEDIA_PEER_ECHOLINK);
    assert(recv_nb(fake_dmr_fd, buf, sizeof(buf), 200) == 55);
    assert(bridge_ms_since(&el_slot->pcm_tx_dmr.last_tx) <= 1);
    core_pcm_bridge_tick(&core, MEDIA_PEER_ECHOLINK);
    assert(recv_nb(fake_dmr_fd, buf, sizeof(buf), 50) < 0);

    close(dmr_slot->u.dmr.sock);
    close(fake_dmr_fd);
}

/* A repeated voice header must stay in the call's outgoing stream; a new stream per
 * copy left an orphan stream that strict masters hold the slot for. */
static void test_dmr_relay_repeated_header_keeps_the_stream(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int dmr1_id, dmr2_id, i;
    uint32_t first_stream;

    media_router_init(&r);
    dmr1_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    dmr2_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    for (i = 0; i < 2; i++) {
        bus.slots[i].router_id = i ? dmr2_id : dmr1_id;
        bus.slots[i].kind = MEDIA_PEER_DMR;
        bus.slots[i].open = 1;
        bus.slots[i].u.dmr.sock = -1;
        bus.slots[i].u.dmr.dmrid = 7141001 + i;
        bus.slots[i].u.dmr.tg = 7141 + i;
    }
    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_DMR_AMBE;
    frame.meta.talker_id = 7141001;
    frame.meta.stream_id = 0x11223344;
    media_core_ingress(&core, dmr1_id, &frame);
    first_stream = bus.slots[1].dmr_tx_stream_id;

    media_core_ingress(&core, dmr1_id, &frame);
    media_core_ingress(&core, dmr1_id, &frame);
    assert(bus.slots[1].dmr_tx_stream_id == first_stream);

    /* A different incoming stream is a new call: it gets its own outgoing stream. */
    frame.kind = MEDIA_FRAME_CALL_END;
    media_core_ingress(&core, dmr1_id, &frame);
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.meta.stream_id = 0x55667788;
    media_core_ingress(&core, dmr1_id, &frame);
    assert(bus.slots[1].dmr_tx_stream_id != first_stream);
}

/* The relay's stale-call check force-released any active ingress held by a DMR
 * peer, so a DMR->EchoLink call lost the bus lock (and the other DMR peers got a
 * stray VTERM) 1.5 s into every over, although no relay call was running. */
static void test_relay_stale_check_leaves_a_pcm_call_alone(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    int dmr_id, el_id;

    media_router_init(&r);
    dmr_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    el_id = media_router_add_peer(&r, MEDIA_PEER_ECHOLINK);
    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    bus.slots[0].router_id = dmr_id;
    bus.slots[0].kind = MEDIA_PEER_DMR;
    bus.slots[0].open = 1;
    bus.slots[0].u.dmr.sock = -1;
    bus.slots[1].router_id = el_id;
    bus.slots[1].kind = MEDIA_PEER_ECHOLINK;
    bus.slots[1].open = 1;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    /* What the DMR->EchoLink pathway does on call start; no relay is involved. */
    media_router_ingress_begin(&r, dmr_id);
    rewind_ms(&core.last_dmr_relay_rx, 5000);
    core_relay_check_stale(&core);

    assert(media_router_active_ingress(&r) == dmr_id);
}

/* A same-kind relay call (YSF<->YSF or DMR<->DMR) has no PCM/silence signal
 * to poll -- if the source's CALL_END/EOT is lost (common on a lossy RF/
 * hotspot link), the router's active_ingress lock must not stay stuck
 * forever, or every other peer is blocked from talking indefinitely. */
static void test_ysf_relay_stale_call_releases_router(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    int ysf1_id, ysf2_id;

    media_router_init(&r);
    ysf1_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
    ysf2_id = media_router_add_peer(&r, MEDIA_PEER_YSF);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    bus.slots[0].router_id = ysf1_id;
    bus.slots[0].kind = MEDIA_PEER_YSF;
    bus.slots[0].open = 1;
    bus.slots[0].u.ysf.sock = -1;
    memset(bus.slots[0].u.ysf.callsign, ' ', sizeof(bus.slots[0].u.ysf.callsign));
    bus.slots[1].router_id = ysf2_id;
    bus.slots[1].kind = MEDIA_PEER_YSF;
    bus.slots[1].open = 1;
    bus.slots[1].u.ysf.sock = -1;
    memset(bus.slots[1].u.ysf.callsign, ' ', sizeof(bus.slots[1].u.ysf.callsign));

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_YSF_AMBE;
    memcpy(frame.meta.netcall.net_src, "HP3ICC    ", 10);
    media_core_ingress(&core, ysf1_id, &frame);
    assert(media_router_active_ingress(&r) == ysf1_id);

    /* No further traffic (EOT lost) -- a tick before the hang window elapses
     * must leave the call active. */
    media_core_tick(&core);
    assert(media_router_active_ingress(&r) == ysf1_id);

    /* Past the hang window -- the watchdog must force-end and release. */
    rewind_ms(&core.last_ysf_relay_rx, 1600);
    media_core_tick(&core);
    assert(media_router_active_ingress(&r) == -1);

    /* Released means a new source can now take the lock. */
    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_YSF_AMBE;
    memcpy(frame.meta.netcall.net_src, "OTHERSTA  ", 10);
    media_core_ingress(&core, ysf2_id, &frame);
    assert(media_router_active_ingress(&r) == ysf2_id);
}

/* YSF<->YSF relay must be transparent: the source radio's real DCH content
 * (radio model/serial/GPS live past the FICH span) must reach the far peer
 * byte-for-byte, unlike DMR->YSF/EchoLink->YSF synthesis which legitimately
 * fabricates that region (no real YSF frame to preserve there). Captures the
 * actual wire bytes over a real loopback socket, mirroring the connect-PTT
 * test's approach, rather than trusting internal state. */
static void ysf_comm_frame(uint8_t pkt[155], uint8_t dt)
{
    static const uint8_t sync[5] = {0xD4U, 0x71U, 0xC9U, 0x63U, 0x4DU};

    memset(pkt, 0, 155);
    memcpy(pkt, "YSFD", 4);
    memcpy(pkt + 4, "CE5RPY    ", 10);
    memcpy(pkt + 14, "CE5RPY    ", 10);
    memcpy(pkt + 24, "ALL       ", 10);
    memcpy(pkt + YSF_FICH_OFFSET_NET, sync, 5);
    ysf_fich_encode_outbound(pkt + YSF_FICH_OFFSET_RX, 1, YSF_FI_COMMUNICATIONS, 6, 0, dt);
}

/* A user's WIRES-X command (Data FR) relayed to the other reflector acted there and
 * linked the two. Only voice-bearing frames may cross; GPS rides inside V/D mode 1. */
static void test_ysf_data_fr_does_not_cross_to_another_reflector(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    uint8_t pkt[155];
    int ysf1_id, ysf2_id, i;

    media_router_init(&r);
    ysf1_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
    ysf2_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    for (i = 0; i < 2; i++) {
        bus.slots[i].router_id = i ? ysf2_id : ysf1_id;
        bus.slots[i].kind = MEDIA_PEER_YSF;
        bus.slots[i].open = 1;
        bus.slots[i].u.ysf.sock = -1;
        memset(bus.slots[i].u.ysf.callsign, ' ', sizeof(bus.slots[i].u.ysf.callsign));
    }
    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    ysf_comm_frame(pkt, YSF_FICH_DT_DATA_FR);
    adapter_ysf_on_wire(&core, ysf1_id, &bus.slots[0].u.ysf, pkt, 155);
    assert(media_router_active_ingress(&r) == -1);

    ysf_comm_frame(pkt, YSF_FICH_DT_VD_MODE2);
    adapter_ysf_on_wire(&core, ysf1_id, &bus.slots[0].u.ysf, pkt, 155);
    assert(media_router_active_ingress(&r) == ysf1_id);
}

/* A header from a callsign the subscriber database does not know (the test has no aliases): the
 * YSF peers relay the callsign and take it as it came; every other leg stays as it was -- with no
 * DMR id to fall back on, DMR and EchoLink never see the call; with the bridge's own DMR id, DMR
 * takes it under that id. other: 0 none, 1 EchoLink, 2 DMR without dmrid, 3 DMR with dmrid. */
static void test_ysf_unknown_callsign_goes_on_to_ysf_peers_only(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    uint8_t pkt[155];
    int i, other;

    for (other = 0; other < 4; other++) {
        media_router_init(&r);
        memset(&bus, 0, sizeof(bus));
        bus.router = &r;
        for (i = 0; i < 2; i++) {
            bus.slots[i].router_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
            bus.slots[i].kind = MEDIA_PEER_YSF;
            bus.slots[i].open = 1;
            bus.slots[i].u.ysf.sock = -1;
            memset(bus.slots[i].u.ysf.callsign, ' ', sizeof(bus.slots[i].u.ysf.callsign));
        }
        bus.n_slots = 2;
        if (other) {
            media_peer_slot_t *o = &bus.slots[bus.n_slots++];

            o->kind = other == 1 ? MEDIA_PEER_ECHOLINK : MEDIA_PEER_DMR;
            o->router_id = media_router_add_peer(&r, o->kind);
            o->open = 1;
            if (other >= 2) {
                o->u.dmr.sock = -1;
                o->u.dmr.tg = 7141;
                o->u.dmr.dmrid = other == 3 ? 7141001 : 0;
                memcpy(o->u.dmr.callsign, "CE5BRG    ", 10);
            }
        }
        media_core_init(&core);
        media_core_bind(&core, &r, &bus, NULL, NULL);

        ysf_comm_frame(pkt, YSF_FICH_DT_VD_MODE2);
        memcpy(pkt + 14, "NOT1D-7   ", 10);
        ysf_fich_encode_outbound(pkt + YSF_FICH_OFFSET_RX, 1, YSF_FI_HEADER, 6, 0, YSF_FICH_DT_VD_MODE2);
        adapter_ysf_on_wire(&core, bus.slots[0].router_id, &bus.slots[0].u.ysf, pkt, 155);

        assert(media_router_active_ingress(&r) == bus.slots[0].router_id);
        if (other != 3)
            assert(memcmp(core.relay_ysf_meta.netcall.net_src, "NOT1D-7   ", 10) == 0);
        if (other == 1)
            assert(bus.slots[2].pcm_rx.phase != MEDIA_CALL_RX_FROM_PEER);
        if (other == 2)
            assert(core.leg_ysf_dmr.phase == MEDIA_CALL_IDLE);
        if (other == 3)
            assert(core.leg_ysf_dmr.phase == MEDIA_CALL_TX_TO_PEER && core.leg_ysf_dmr.call.talker_id == 7141001);
    }
}

static int ysf_cp_next_fi(media_core_t *core, int fd, media_peer_slot_t *slot, uint8_t *dgid)
{
    uint8_t buf[160];
    uint8_t fi, fn, ft, cm, dt;

    rewind_ms(&slot->cp_last_tx, 100);
    media_core_tick(core);
    if (recv_nb(fd, buf, sizeof(buf), 50) != 155)
        return -1;
    assert(ysf_fich_decode_fields(buf, &fi, &fn, &ft, &cm, &dt) == 0);
    *dgid = ysf_fich_get_dgid();
    if (fi == YSF_FI_COMMUNICATIONS) {
        static const uint8_t silence[13] = {0x7B, 0xB2, 0x8E, 0x43, 0x36, 0xE4, 0xA2,
                                            0x39, 0x78, 0x49, 0x33, 0x68, 0x33};
        assert(memcmp(buf + YSF_FICH_OFFSET_NET + 35, silence, 13) == 0);
    }
    return fi;
}

/* After the DG-ID activation burst, a real transmission so the room registers the
 * bridge: header, 0.5 s of silence, terminator -- on connect/reconnect only. */
static void test_ysf_connect_ptt_after_link(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_peer_slot_t *slot;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int fd, i, ysf_id, other_id;
    uint8_t dgid = 0;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(fd, (struct sockaddr *)&addr, &alen) == 0);

    media_router_init(&r);
    ysf_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
    other_id = media_router_add_peer(&r, MEDIA_PEER_DMR);
    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 1;
    slot = &bus.slots[0];
    slot->router_id = ysf_id;
    slot->kind = MEDIA_PEER_YSF;
    slot->open = 1;
    slot->u.ysf.sock = socket(AF_INET, SOCK_DGRAM, 0);
    slot->u.ysf.peer = addr;
    slot->u.ysf.dgid = 5;
    memcpy(slot->u.ysf.callsign, "CE5RPY    ", 10);
    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    slot->u.ysf.linked = 1;
    media_core_tick(&core);
    assert(recv_nb(fd, (uint8_t[160]){0}, 160, 50) < 0); /* waits CONNECT_PTT_START_DELAY_MS */

    /* A call holding the bus postpones it. */
    media_router_ingress_begin(&r, other_id);
    rewind_ms(&slot->cp_start, 2100);
    media_core_tick(&core);
    assert(recv_nb(fd, (uint8_t[160]){0}, 160, 50) < 0);
    media_router_ingress_end(&r, other_id);

    assert(ysf_cp_next_fi(&core, fd, slot, &dgid) == YSF_FI_HEADER && dgid == 5);
    for (i = 0; i < 5; i++)
        assert(ysf_cp_next_fi(&core, fd, slot, &dgid) == YSF_FI_COMMUNICATIONS && dgid == 5);
    assert(ysf_cp_next_fi(&core, fd, slot, &dgid) == YSF_FI_TERMINATOR);
    assert(ysf_cp_next_fi(&core, fd, slot, &dgid) == -1); /* once per link */

    /* Reconnect: link lost and regained. */
    slot->u.ysf.linked = 0;
    media_core_tick(&core);
    slot->u.ysf.linked = 1;
    media_core_tick(&core);
    rewind_ms(&slot->cp_start, 2100);
    assert(ysf_cp_next_fi(&core, fd, slot, &dgid) == YSF_FI_HEADER);

    close(slot->u.ysf.sock);
    close(fd);
}

/* The YSF reconnect slept ~3.5 s inside the engine loop (YSFP wait + DG-ID burst),
 * stalling every other peer. Each step now runs on its own tick. */
static void test_ysf_reconnect_does_not_block_the_loop(void)
{
    peer_ysf_t p;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    struct timespec t0;
    uint8_t buf[160];
    int fd, frames = 0, i;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(fd, (struct sockaddr *)&addr, &alen) == 0);
    assert(peer_ysf_open(&p, "127.0.0.1", ntohs(addr.sin_port), "CE5RPY", 5) == 0);

    clock_gettime(CLOCK_MONOTONIC, &t0);
    peer_ysf_tick(&p);
    assert(bridge_ms_since(&t0) < 50);
    assert(recv_nb(fd, buf, sizeof(buf), 50) == 14 && memcmp(buf, "YSFP", 4) == 0);

    p.linked = 1; /* the reflector answers while the burst is still going out */
    for (i = 0; i < 200 && p.rc_step; i++) {
        assert(!peer_ysf_linked(&p));
        clock_gettime(CLOCK_MONOTONIC, &p.rc_due);
        clock_gettime(CLOCK_MONOTONIC, &t0);
        peer_ysf_tick(&p);
        assert(bridge_ms_since(&t0) < 50);
        if (recv_nb(fd, buf, sizeof(buf), 20) == 155)
            frames++;
    }
    assert(frames == YSF_ACTIVATION_FRAMES);
    assert(peer_ysf_linked(&p));

    peer_ysf_close(&p);
    close(fd);
}

static void test_ysf_relay_voice_frame_is_transparent(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    media_bus_frame_t frame;
    media_peer_slot_t *ysf2_slot;
    int ysf1_id, ysf2_id, fake_reflector_fd, n, i;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    uint8_t buf[160];
    uint8_t marker[40];

    fake_reflector_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fake_reflector_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fake_reflector_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(fake_reflector_fd, (struct sockaddr *)&addr, &alen) == 0);

    media_router_init(&r);
    ysf1_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
    ysf2_id = media_router_add_peer(&r, MEDIA_PEER_YSF);

    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    bus.slots[0].router_id = ysf1_id;
    bus.slots[0].kind = MEDIA_PEER_YSF;
    bus.slots[0].open = 1;
    bus.slots[0].u.ysf.sock = -1;
    memset(bus.slots[0].u.ysf.callsign, ' ', sizeof(bus.slots[0].u.ysf.callsign));

    ysf2_slot = &bus.slots[1];
    ysf2_slot->router_id = ysf2_id;
    ysf2_slot->kind = MEDIA_PEER_YSF;
    ysf2_slot->open = 1;
    ysf2_slot->u.ysf.sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(ysf2_slot->u.ysf.sock >= 0);
    ysf2_slot->u.ysf.dgid = 82;
    memset(ysf2_slot->u.ysf.callsign, ' ', sizeof(ysf2_slot->u.ysf.callsign));
    memcpy(ysf2_slot->u.ysf.callsign, "N0CALL-LNK", 10);
    ysf2_slot->u.ysf.peer.sin_family = AF_INET;
    ysf2_slot->u.ysf.peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ysf2_slot->u.ysf.peer.sin_port = addr.sin_port;

    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_CALL_BEGIN;
    frame.codec = CODEC_YSF_AMBE;
    memcpy(frame.meta.netcall.net_src, "HP3ICC    ", 10);
    media_core_ingress(&core, ysf1_id, &frame);
    n = recv_nb(fake_reflector_fd, buf, sizeof(buf), 200);
    assert(n == 155 && memcmp(buf, "YSFD", 4) == 0); /* HEADER, drained */

    for (i = 0; i < 40; i++)
        marker[i] = (uint8_t)(0x10 + i);

    memset(&frame, 0, sizeof(frame));
    frame.kind = MEDIA_FRAME_VOICE;
    frame.codec = CODEC_YSF_AMBE;
    memcpy(frame.meta.netcall.net_src, "HP3ICC    ", 10);
    memcpy(frame.payload.ysf_payload120 + 80, marker, sizeof(marker));
    media_core_ingress(&core, ysf1_id, &frame);

    n = recv_nb(fake_reflector_fd, buf, sizeof(buf), 200);
    assert(n == 155 && memcmp(buf, "YSFD", 4) == 0);
    /* payload120 lands at wire offset 35 (YSF_FICH_OFFSET_NET); the marker
     * at payload120[80:120) is wire[115:155) -- must survive byte-for-byte,
     * not be overwritten by DCH/FICH synthesis meant for non-YSF sources. */
    assert(memcmp(buf + 115, marker, sizeof(marker)) == 0);
    /* The one thing that IS always rewritten: DGID always follows this
     * destination peer's own configured value, never the source's. */
    {
        uint8_t fi, fn, ft, cm, dt;

        assert(ysf_fich_decode_fields(buf, &fi, &fn, &ft, &cm, &dt) == 0);
        assert(ysf_fich_get_dgid() == 82);
    }

    close(ysf2_slot->u.ysf.sock);
    close(fake_reflector_fd);
}

/* The SharkRF openSPOT1 sends no HEADER: its transmissions start on voice. A reflector that opens
 * a stream only on a HEADER dropped the whole relayed call. */
static void test_ysf_relay_late_entry_sends_a_header_first(void)
{
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    uint8_t pkt[155], buf[160];
    uint8_t fi, fn, ft, cm, dt;
    int fd, i;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(fd, (struct sockaddr *)&addr, &alen) == 0);

    media_router_init(&r);
    memset(&bus, 0, sizeof(bus));
    bus.router = &r;
    bus.n_slots = 2;
    for (i = 0; i < 2; i++) {
        bus.slots[i].router_id = media_router_add_peer(&r, MEDIA_PEER_YSF);
        bus.slots[i].kind = MEDIA_PEER_YSF;
        bus.slots[i].open = 1;
        bus.slots[i].u.ysf.sock = -1;
        memcpy(bus.slots[i].u.ysf.callsign, "N0CALL-LNK", 10);
    }
    bus.slots[1].u.ysf.sock = socket(AF_INET, SOCK_DGRAM, 0);
    assert(bus.slots[1].u.ysf.sock >= 0);
    bus.slots[1].u.ysf.peer = addr;
    media_core_init(&core);
    media_core_bind(&core, &r, &bus, NULL, NULL);

    ysf_comm_frame(pkt, YSF_FICH_DT_VD_MODE2);
    memcpy(pkt + 14, "HP3ICC-FT3", 10);
    for (i = 0; i < 2; i++)
        adapter_ysf_on_wire(&core, bus.slots[0].router_id, &bus.slots[0].u.ysf, pkt, 155);

    assert(recv_nb(fd, buf, sizeof(buf), 200) == 155);
    assert(ysf_fich_decode_fields(buf, &fi, &fn, &ft, &cm, &dt) == 0 && fi == YSF_FI_HEADER);
    assert(memcmp(buf + 14, "HP3ICC-FT3", 10) == 0);
    for (i = 0; i < 2; i++) {
        assert(recv_nb(fd, buf, sizeof(buf), 200) == 155);
        assert(ysf_fich_decode_fields(buf, &fi, &fn, &ft, &cm, &dt) == 0 && fi == YSF_FI_COMMUNICATIONS);
    }
    assert(recv_nb(fd, buf, sizeof(buf), 50) <= 0);

    close(bus.slots[1].u.ysf.sock);
    close(fd);
}

static void late_entry_bus(media_core_t *core, media_router_t *r, media_peer_bus_t *bus,
                           adn_bridge_aliases_t *aliases, int bridge_id)
{
    media_router_init(r);
    setup_ysf_dmr_bus(bus, r, media_router_add_peer(r, MEDIA_PEER_DMR),
                      media_router_add_peer(r, MEDIA_PEER_YSF));
    bus->slots[0].u.dmr.dmrid = bridge_id;
    memcpy(bus->slots[0].u.dmr.callsign, "CE5BRG    ", 10);
    media_core_init(core);
    media_core_bind(core, r, bus, NULL, aliases);
}

/* Without a HEADER the DMR leg went out under the bridge's own id: the talker has to come from the
 * src field every YSFD carries, and DMR still gets a voice header. A callsign with no DMR id and no
 * bridge id to fall back on stays off DMR, as it does with a HEADER. */
static void test_ysf_dmr_late_entry_takes_the_talker_from_the_wire(void)
{
    static const char json[] = "{\"results\":[{\"id\":7140001,\"callsign\":\"HP3ICC\"}]}";
    char dir[] = "/tmp/adn-test-late-XXXXXX";
    char path[64];
    adn_bridge_aliases_cfg_t acfg;
    adn_bridge_aliases_t *aliases = NULL;
    media_core_t core;
    media_router_t r;
    media_peer_bus_t bus;
    uint8_t pkt[155], voice[33];
    FILE *fp;
    int bridge_id;

    assert(mkdtemp(dir));
    snprintf(path, sizeof(path), "%s/subscriber_ids.json", dir);
    fp = fopen(path, "w");
    assert(fp && fputs(json, fp) >= 0 && fclose(fp) == 0);
    adn_bridge_aliases_cfg_init(&acfg);
    snprintf(acfg.data_dir, sizeof(acfg.data_dir), "%s", dir);
    acfg.subscriber_url[0] = '\0';
    acfg.checksum_url[0] = '\0';
    assert(adn_bridge_aliases_load(&acfg, &aliases) == 0);

    for (bridge_id = 0; bridge_id <= 7141001; bridge_id += 7141001) {
        late_entry_bus(&core, &r, &bus, aliases, bridge_id);
        ysf_comm_frame(pkt, YSF_FICH_DT_VD_MODE2);
        memcpy(pkt + 14, "HP3ICC-FT3", 10);
        adapter_ysf_on_wire(&core, bus.slots[1].router_id, &bus.slots[1].u.ysf, pkt, 155);
        assert(core.leg_ysf_dmr.phase == MEDIA_CALL_TX_TO_PEER);
        assert(core.leg_ysf_dmr.call.talker_id == 7140001);
        assert(memcmp(core.leg_ysf_dmr.call.netcall.net_src, "HP3ICC-FT3", 10) == 0);
        assert(modeconv_get_dmr(core.mc_ysf_dmr, voice) == MODECONV_TAG_HEADER);

        late_entry_bus(&core, &r, &bus, aliases, bridge_id);
        memcpy(pkt + 14, "NOT1D-7   ", 10);
        adapter_ysf_on_wire(&core, bus.slots[1].router_id, &bus.slots[1].u.ysf, pkt, 155);
        if (bridge_id)
            assert(core.leg_ysf_dmr.phase == MEDIA_CALL_TX_TO_PEER
                   && core.leg_ysf_dmr.call.talker_id == bridge_id);
        else
            assert(core.leg_ysf_dmr.phase == MEDIA_CALL_IDLE);
    }

    adn_bridge_aliases_free(aliases);
    unlink(path);
    rmdir(dir);
}

int main(void)
{
    test_init_defaults();
    test_ingress_drops_when_blocked();
    test_dmr_call_begin_takes_ingress();
    test_shared_phase_no_cross_peer_preempt();
    test_el_dmr_call_begin_takes_rx_phase();
    test_alsa_dmr_call_begin_takes_rx_phase();
    test_el_and_alsa_both_rx_independently_from_same_dmr_call();
    test_el_dmr_process_el_audio_pauses_during_connect_ptt();
    test_el_ysf_call_begin_takes_rx_phase();
    test_alsa_ysf_call_begin_takes_rx_phase();
    test_multi_dmr_fanout_gets_distinct_tx_state();
    test_dmr_relay_two_peers();
    test_el_tx_fanout_dmr_and_ysf_concurrent();
    test_three_kind_bus_relay_direct_pcm_concurrent();
    test_connect_ptt_sequence_timing_and_privacy();
    test_pcm_bridge_connect_ptt_paces_frames();
    test_pcm_dmr_underrun_keeps_stream_going();
    test_pcm_dmr_paces_from_the_schedule_not_the_tick();
    test_ysf_relay_stale_call_releases_router();
    test_relay_stale_check_leaves_a_pcm_call_alone();
    test_dmr_relay_repeated_header_keeps_the_stream();
    test_ysf_relay_voice_frame_is_transparent();
    test_ysf_relay_late_entry_sends_a_header_first();
    test_ysf_dmr_late_entry_takes_the_talker_from_the_wire();
    test_ysf_data_fr_does_not_cross_to_another_reflector();
    test_ysf_unknown_callsign_goes_on_to_ysf_peers_only();
    test_ysf_connect_ptt_after_link();
    test_ysf_reconnect_does_not_block_the_loop();
    test_dmr_tx_embedded_lc_independent_per_destination();
    printf("test_media_core: ok\n");
    return 0;
}
