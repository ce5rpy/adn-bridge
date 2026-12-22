/*
 * media_core — YSF<->DMR pathway (ported from bridge.c + adapters/dmr.c + adapters/ysf.c).
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "media/core_ysf_dmr.h"

#include "adapters/dmr.h"
#include "adapters/ysf.h"
#include "log.h"
#include "media/bridge_util.h"
#include "media/identity.h"
#include "media/log_flow.h"
#include "mmdvm/modeconv_wrap.h"
#include "session/dmr_wire.h"
#include "talker_alias.h"

#include <string.h>

#define DMR_FRAME_MS   55
#define YSF_FRAME_MS   90
#define CONNECT_PTT_MS 500               /* on-air duration of each connect-PTT burst (4000 and real TG alike) */
#define CONNECT_PTT_START_DELAY_MS 2000  /* silent gap after DMR connects, before the first connect-PTT starts */
#define CONNECT_PTT_GAP_MS         4000  /* silent gap after the 4000 clear-PTT ends, before the real-TG PTT starts */
#define DMR_CLEAR_DYNAMIC_TG 4000

static void core_ysf_dmr_abort_connect_ptt(media_core_t *core);

/* Force-take: release whoever is active (if not us) then take. Mirrors
 * adapter_dmr_router_take/adapter_ysf_router_take — "last keyed wins"
 * half-duplex semantics, not a hard block (only 2 peers in this layout). */
static int core_router_take(media_core_t *core, int peer_id)
{
    int active;

    if (!core->router || peer_id < 0)
        return 1;
    active = media_router_active_ingress(core->router);
    if (active >= 0 && active != peer_id)
        media_router_ingress_end(core->router, active);
    if (!media_router_ingress_allowed(core->router, peer_id))
        return 0;
    media_router_ingress_begin(core->router, peer_id);
    return 1;
}

static void core_router_release_active(media_core_t *core)
{
    int active;

    if (!core->router)
        return;
    active = media_router_active_ingress(core->router);
    if (active >= 0)
        media_router_ingress_end(core->router, active);
}

static int core_dmr_tx_tg(const media_peer_slot_t *slot, peer_dmr_t *dmr)
{
    if (slot->cp_active && slot->cp_tg > 0)
        return slot->cp_tg;
    return dmr ? dmr->tg : 0;
}

/* Wire-correct multi-destination fan-out: each DMR destination connection
 * gets its own seq/stream, not one shared across all of them (Fase 5). Call
 * at every "new call toward DMR" point, mirroring core->leg_ysf_dmr.dmr_seq/call.stream_id
 * reset for the single-shared-field bookkeeping kept for logging. */
static void core_reset_dmr_tx_slots(media_core_t *core)
{
    int i;

    if (!core->bus)
        return;
    for (i = 0; i < core->bus->n_slots; i++) {
        media_peer_slot_t *slot = &core->bus->slots[i];

        if (slot->kind != MEDIA_PEER_DMR)
            continue;
        slot->dmr_tx_seq = 0;
        slot->dmr_tx_stream_id = bridge_new_stream_id();
    }
}

/* ---- DMRA sidechain (talker alias assembly) ---- */

void core_ysf_dmr_merge_dmra(media_core_t *core, const media_bus_frame_t *frame)
{
    char decoded[32];
    int rf = frame->payload.dmra.rf;
    int block_id = frame->payload.dmra.block_id;

    if (core->dmra.rf != 0 && core->dmra.rf != rf)
        memset(&core->dmra, 0, sizeof(core->dmra));
    core->dmra.rf = rf;
    memcpy(core->dmra.blocks[block_id], frame->payload.dmra.block7, 7);
    core->dmra.have |= (1U << (unsigned)block_id);

    if (dmra_decode_blocks(core->dmra.blocks, core->dmra.have, decoded, sizeof(decoded))) {
        strncpy(core->dmra.text, decoded, sizeof(core->dmra.text) - 1);
        core->dmra.text[sizeof(core->dmra.text) - 1] = '\0';
        LOG_DMR_DEBUG("DMR DMRA rf=%d block=%d text='%s'\n", rf, block_id, core->dmra.text);
    }
}

/* ---- egress: DMR<-YSF (fan-out to all DMR peers) ---- */

static void core_dmr_tx_one(media_core_t *core, media_peer_slot_t *slot,
                            uint8_t frame_type, const uint8_t *voice33)
{
    peer_dmr_t *dmr;
    dmr_tx_args_t args;

    if (!slot || !slot->open)
        return;
    dmr = &slot->u.dmr;

    /* The synthetic PTT to TG 4000 (clear_dynamic_tg) must be a private
     * (unit) call, not group -- receivers key on this bit to treat it as a
     * control code instead of routing/repeating it as a real group call
     * (see adn-bridge's own block_private and new-adn-server's dst==4000
     * private-call special case). */
    if (slot->cp_active && slot->cp_clearing)
        frame_type |= DMRD_CALL_PRIVATE;

    args.peer = dmr;
    args.bridge_dmrid = dmr->dmrid;
    args.talker_rf_id = (core->leg_ysf_dmr.call.talker_id > 0) ? core->leg_ysf_dmr.call.talker_id : dmr->dmrid;
    args.tx_tg = core_dmr_tx_tg(slot, dmr);
    args.seq = &slot->dmr_tx_seq;
    args.stream_id = slot->dmr_tx_stream_id;
    args.last_tx = &core->leg_ysf_dmr.last_dmr_tx;
    args.emb_raw = slot->dmr_emb_raw;
    adapter_dmr_egress_dmrd(&args, frame_type, voice33);
}

typedef struct {
    media_core_t *core;
    uint8_t       frame_type;
    const uint8_t *voice33;
} core_fanout_dmrd_ctx_t;

static int core_fanout_dmrd_cb(int dst_id, media_peer_kind_t kind, void *vctx)
{
    core_fanout_dmrd_ctx_t *ctx = vctx;
    media_peer_slot_t *slot;

    if (kind != MEDIA_PEER_DMR)
        return 0;
    slot = media_peer_bus_slot_mut(ctx->core->bus, dst_id);
    core_dmr_tx_one(ctx->core, slot, ctx->frame_type, ctx->voice33);
    return 0;
}

static void core_send_dmrd(media_core_t *core, uint8_t frame_type, const uint8_t *voice33)
{
    core_fanout_dmrd_ctx_t ctx = { core, frame_type, voice33 };
    int src = media_router_find_first(core->router, MEDIA_PEER_YSF);

    if (core->router && src >= 0)
        media_router_fanout(core->router, src, core_fanout_dmrd_cb, &ctx);
}

/* ---- egress: YSF<-DMR (fan-out to all YSF peers) ---- */

typedef struct {
    media_core_t   *core;
    uint8_t         fi, ft, cm, fich_fn, net_cnt;
    const uint8_t  *payload120;
    const uint8_t  *csd1, *csd2;
} core_fanout_ysfd_ctx_t;

static int core_fanout_ysfd_cb(int dst_id, media_peer_kind_t kind, void *vctx)
{
    core_fanout_ysfd_ctx_t *ctx = vctx;
    peer_ysf_t *ysf;
    ysf_tx_args_t args;

    if (kind != MEDIA_PEER_YSF)
        return 0;
    ysf = media_peer_bus_ysf(ctx->core->bus, dst_id);
    if (!ysf)
        return 0;

    args = (ysf_tx_args_t){
        .peer = ysf,
        .repeater_callsign = ysf->callsign,
        .meta = &ctx->core->leg_ysf_dmr.call.netcall,
        .last_tx = &ctx->core->leg_ysf_dmr.last_ysf_tx,
        .dgid_cfg = ysf->dgid,
    };
    adapter_ysf_egress_ysfd(&args, ctx->fi, ctx->ft, ctx->cm, ctx->fich_fn, ctx->net_cnt,
                            ctx->payload120, ctx->csd1, ctx->csd2);
    return 0;
}

static int core_send_ysfd(media_core_t *core, uint8_t fi, uint8_t ft, uint8_t cm,
                          uint8_t fich_fn, uint8_t net_cnt, const uint8_t *payload120,
                          const uint8_t csd1[20], const uint8_t csd2[20])
{
    core_fanout_ysfd_ctx_t ctx = { core, fi, ft, cm, fich_fn, net_cnt, payload120, csd1, csd2 };
    int src = media_router_find_first(core->router, MEDIA_PEER_DMR);

    if (core->router && src >= 0)
        return media_router_fanout(core->router, src, core_fanout_ysfd_cb, &ctx) > 0;
    return 0;
}

/* ---- DMR ingress (peer -> YSF egress via ModeConv) ---- */

static void core_begin_dmr_to_ysf(media_core_t *core, int src_router_id,
                                  const media_bus_frame_t *frame)
{
    if (!core_router_take(core, src_router_id))
        return;
    core->leg_ysf_dmr.phase = MEDIA_CALL_TX_TO_PEER;
    core->leg_ysf_dmr.call.stream_id = frame->meta.stream_id != 0 ? frame->meta.stream_id
                                                       : bridge_new_stream_id();
    core->leg_ysf_dmr.dmr_seq = frame->wire_seq;
    core->leg_ysf_dmr.dmr_voice_frames = 0;
    core->leg_ysf_dmr.dmr_tx_frames = 0;
    core->leg_ysf_dmr.ysf_cnt = 0;
    modeconv_reset(core->mc_ysf_dmr);
}

/* Identity (alias DB lookup + logging) only makes sense on call-begin — not
 * on every voice frame, which was wasted work and confusing "dmr->ysf" log
 * spam even in layouts with no YSF peer at all. */
static void core_ysf_dmr_resolve_identity(media_core_t *core, int src_router_id,
                                          const media_bus_frame_t *frame)
{
    peer_dmr_t *dmr = media_peer_bus_dmr(core->bus, src_router_id);
    identity_dmr_ctx_t ctx = {
        core->aliases, dmr ? dmr->dmrid : 0, dmr ? dmr->callsign : NULL,
        core->dmra.text, core->dmra.rf,
    };

    identity_resolve_dmr_to_ysf(&core->leg_ysf_dmr.call.netcall, &ctx, frame->meta.talker_id, frame->wire_dst);
    core->leg_ysf_dmr.call.talker_id = frame->meta.talker_id;
}

void core_ysf_dmr_ingress_dmr(media_core_t *core, int src_router_id, const media_bus_frame_t *frame)
{
    switch (frame->kind) {
    case MEDIA_FRAME_CALL_BEGIN: {
        uint8_t dtype = DMRD_DTYPE_VHEAD;
        int is_new_call = core->leg_ysf_dmr.phase == MEDIA_CALL_IDLE
                           || (frame->meta.stream_id != 0 && frame->meta.stream_id != core->leg_ysf_dmr.call.stream_id);

        core_ysf_dmr_resolve_identity(core, src_router_id, frame);
        if (is_new_call) {
            core_begin_dmr_to_ysf(core, src_router_id, frame);
            LOG_DMR_INFO("%s call start (src %.10s)\n",
                         media_flow_label(MEDIA_PEER_DMR, MEDIA_PEER_YSF),
                         core->leg_ysf_dmr.call.netcall.net_src);
        }
        /* YSF2DMR: putDMRHeader only on transition to VHEAD (m_dmrLastDT gate). */
        if (dtype != core->leg_ysf_dmr.dmr_last_dtype)
            modeconv_put_dmr_header(core->mc_ysf_dmr);
        else
            LOG_DMR_DEBUG("%s ignore duplicate VHEAD (src %.10s)\n",
                         media_flow_label(MEDIA_PEER_DMR, MEDIA_PEER_YSF), core->leg_ysf_dmr.call.netcall.net_src);
        core->leg_ysf_dmr.dmr_last_dtype = dtype;
        return;
    }
    case MEDIA_FRAME_CALL_END:
        if (core->leg_ysf_dmr.phase != MEDIA_CALL_IDLE)
            modeconv_put_dmr_eot(core->mc_ysf_dmr);
        core->leg_ysf_dmr.dmr_last_dtype = DMRD_DTYPE_VTERM;
        return;
    case MEDIA_FRAME_VOICE:
        if (core->leg_ysf_dmr.phase == MEDIA_CALL_IDLE) {
            core_ysf_dmr_resolve_identity(core, src_router_id, frame);
            core_begin_dmr_to_ysf(core, src_router_id, frame);
            modeconv_put_dmr_header(core->mc_ysf_dmr);
            LOG_DMR_INFO("%s late entry (src %.10s)\n",
                         media_flow_label(MEDIA_PEER_DMR, MEDIA_PEER_YSF), core->leg_ysf_dmr.call.netcall.net_src);
        }
        modeconv_put_dmr_voice(core->mc_ysf_dmr, frame->payload.dmr_voice33);
        core->leg_ysf_dmr.dmr_voice_frames++;
        core->leg_ysf_dmr.dmr_last_dtype = frame->wire_dtype;
        return;
    default:
        return;
    }
}

/* Drain one ModeConv->DMR unit (called from tick, paced at DMR_FRAME_MS). */
static void core_emit_dmr_from_conv(media_core_t *core)
{
    uint8_t voice[33];
    unsigned int tag = modeconv_get_dmr(core->mc_ysf_dmr, voice);
    uint8_t slot_bit = core->dmr_slot_bit;

    if (tag == MODECONV_TAG_NODATA)
        return;

    if (tag == MODECONV_TAG_HEADER) {
        int i;
        for (i = 0; i < 3; i++)
            core_send_dmrd(core, (uint8_t)(slot_bit | (DMRD_FT_DATA_SYNC << 4) | DMRD_DTYPE_VHEAD), NULL);
        return;
    }
    if (tag == MODECONV_TAG_EOT) {
        while ((core->leg_ysf_dmr.dmr_tx_frames % 6) != 0) {
            uint8_t n = (uint8_t)(core->leg_ysf_dmr.dmr_tx_frames % 6);
            core_send_dmrd(core, (uint8_t)(slot_bit | n), DMR_SILENCE_DATA);
            core->leg_ysf_dmr.dmr_tx_frames++;
        }
        core_send_dmrd(core, (uint8_t)(slot_bit | (DMRD_FT_DATA_SYNC << 4) | DMRD_DTYPE_VTERM), voice);
        LOG_DMR_INFO("%s call end (%d DMR frames out, talker %.10s)\n",
                     media_flow_label(MEDIA_PEER_YSF, MEDIA_PEER_DMR),
                     core->leg_ysf_dmr.dmr_tx_frames, core->leg_ysf_dmr.call.netcall.net_src);
        core_router_release_active(core);
        core->leg_ysf_dmr.phase = MEDIA_CALL_IDLE;
        core->leg_ysf_dmr.dmr_voice_frames = 0;
        core->leg_ysf_dmr.dmr_tx_frames = 0;
        core->leg_ysf_dmr.ysf_voice_frames = 0;
        core->leg_ysf_dmr.call.talker_id = 0;
        core->leg_ysf_dmr.ysf_cnt = 0;
        core->leg_ysf_dmr.dmr_last_dtype = 0;
        memset(&core->dmra, 0, sizeof(core->dmra));
        bridge_call_meta_clear(&core->leg_ysf_dmr.call.netcall);
        modeconv_reset(core->mc_ysf_dmr);
        return;
    }
    if (tag == MODECONV_TAG_DATA) {
        uint8_t n = (uint8_t)(core->leg_ysf_dmr.dmr_tx_frames % 6);
        uint8_t b15 = (uint8_t)(n == 0 ? (slot_bit | (DMRD_FT_VOICE_SYNC << 4)) : (slot_bit | n));
        core_send_dmrd(core, b15, voice);
        core->leg_ysf_dmr.dmr_tx_frames++;
    }
}

/* ---- YSF ingress (peer -> DMR egress via ModeConv) ---- */

static void core_begin_ysf_to_dmr(media_core_t *core, int src_router_id)
{
    if (!core_router_take(core, src_router_id))
        return;
    core->leg_ysf_dmr.phase = MEDIA_CALL_TX_TO_PEER;
    core->leg_ysf_dmr.call.stream_id = bridge_new_stream_id();
    core->leg_ysf_dmr.dmr_seq = 0;
    core->leg_ysf_dmr.dmr_tx_frames = 0;
    core->leg_ysf_dmr.dmr_voice_frames = 0;
    core->leg_ysf_dmr.ysf_voice_frames = 0;
    core_reset_dmr_tx_slots(core);
    modeconv_reset(core->mc_ysf_dmr);
}

/* A transmission with no HEADER (the SharkRF openSPOT1 starts on voice): the talker comes from
 * the src field every YSFD carries, resolved as the HEADER path does. */
static int core_begin_ysf_late_entry(media_core_t *core, int src_router_id, const media_bus_frame_t *frame)
{
    static int no_id_log;
    peer_dmr_t *dmr = media_peer_bus_primary_dmr(core->bus);
    identity_ysf_ctx_t ctx = { core->aliases, dmr ? dmr->dmrid : 0, dmr ? dmr->callsign : NULL };
    bridge_call_meta_t netcall = frame->meta.netcall;
    int rf_id = 0;

    if (!identity_resolve_ysf_wire_src(&netcall, &rf_id, &ctx, (const uint8_t *)frame->meta.netcall.net_src)) {
        if (bridge_dbg_periodic(&no_id_log))
            LOG_YSF_WARNING("YSF %.10s without HEADER: no talker DMR id, not sent to DMR\n",
                            frame->meta.netcall.net_src);
        return 0;
    }
    core_ysf_dmr_abort_connect_ptt(core);
    core_begin_ysf_to_dmr(core, src_router_id);
    if (core->leg_ysf_dmr.phase == MEDIA_CALL_IDLE)
        return 0;
    core->leg_ysf_dmr.call.netcall = netcall;
    core->leg_ysf_dmr.call.talker_id = rf_id;
    modeconv_put_ysf_header(core->mc_ysf_dmr);
    LOG_DMR_INFO("%s late entry (talker %.10s id %d)\n",
                 media_flow_label(MEDIA_PEER_YSF, MEDIA_PEER_DMR), netcall.net_src, rf_id);
    return 1;
}

void core_ysf_dmr_ingress_ysf(media_core_t *core, int src_router_id, const media_bus_frame_t *frame)
{
    switch (frame->kind) {
    case MEDIA_FRAME_CALL_BEGIN:
        core->leg_ysf_dmr.call.netcall = frame->meta.netcall;
        core->leg_ysf_dmr.call.talker_id = frame->meta.talker_id;
        if (core->leg_ysf_dmr.phase == MEDIA_CALL_IDLE) {
            core_ysf_dmr_abort_connect_ptt(core);
            core_begin_ysf_to_dmr(core, src_router_id);
            LOG_DMR_INFO("%s call start (talker %.10s id %d)\n",
                         media_flow_label(MEDIA_PEER_YSF, MEDIA_PEER_DMR),
                         core->leg_ysf_dmr.call.netcall.net_src, core->leg_ysf_dmr.call.talker_id);
        }
        modeconv_put_ysf_header(core->mc_ysf_dmr);
        return;
    case MEDIA_FRAME_CALL_END:
        if (core->leg_ysf_dmr.phase != MEDIA_CALL_IDLE) {
            modeconv_put_ysf_eot(core->mc_ysf_dmr);
            LOG_DMR_INFO("%s terminator (%d voice frames in)\n",
                         media_flow_label(MEDIA_PEER_YSF, MEDIA_PEER_DMR), core->leg_ysf_dmr.ysf_voice_frames);
        }
        return;
    case MEDIA_FRAME_VOICE:
        if (core->leg_ysf_dmr.phase == MEDIA_CALL_IDLE && !core_begin_ysf_late_entry(core, src_router_id, frame))
            return;
        if (frame->wire_dtype != YSF_DT_VD_MODE2)
            LOG_YSF_DEBUG("YSF VOICE dt=%u (HP3ICC; YSF2DMR expects dt=2, using repack+putYSF)\n",
                          (unsigned)frame->wire_dtype);
        modeconv_put_ysf_payload(core->mc_ysf_dmr, frame->payload.ysf_payload120);
        core->leg_ysf_dmr.ysf_voice_frames++;
        return;
    default:
        return;
    }
}

/* Drain one ModeConv->YSF unit (called from tick, paced at YSF_FRAME_MS). */
static int core_emit_ysf_from_conv(media_core_t *core)
{
    uint8_t payload[120];
    unsigned int tag;

    memset(payload, 0, sizeof(payload));
    tag = modeconv_get_ysf(core->mc_ysf_dmr, payload);
    if (tag == MODECONV_TAG_NODATA)
        return 0;

    if (tag == MODECONV_TAG_HEADER) {
        uint8_t csd1[20], csd2[20];

        core->leg_ysf_dmr.ysf_cnt = 0;
        ysf_tx_fill_csd(&core->leg_ysf_dmr.call.netcall, csd1, csd2);
        core_send_ysfd(core, YSF_FI_HEADER, YSF_FICH_FT, YSF_FICH_CM, 0, 0, NULL, csd1, csd2);
        core->leg_ysf_dmr.ysf_cnt = 1;
        return 1;
    }
    if (tag == MODECONV_TAG_EOT) {
        uint8_t csd1[20], csd2[20];

        ysf_tx_fill_csd(&core->leg_ysf_dmr.call.netcall, csd1, csd2);
        core_send_ysfd(core, YSF_FI_TERMINATOR, YSF_FICH_FT, YSF_FICH_CM, 0,
                       core->leg_ysf_dmr.ysf_cnt, NULL, csd1, csd2);
        LOG_DMR_INFO("%s call end (%d voice frames in)\n",
                     media_flow_label(MEDIA_PEER_DMR, MEDIA_PEER_YSF), core->leg_ysf_dmr.dmr_voice_frames);
        core_router_release_active(core);
        core->leg_ysf_dmr.phase = MEDIA_CALL_IDLE;
        core->leg_ysf_dmr.dmr_voice_frames = 0;
        core->leg_ysf_dmr.dmr_tx_frames = 0;
        core->leg_ysf_dmr.ysf_voice_frames = 0;
        core->leg_ysf_dmr.call.talker_id = 0;
        core->leg_ysf_dmr.ysf_cnt = 0;
        core->leg_ysf_dmr.dmr_last_dtype = 0;
        memset(&core->dmra, 0, sizeof(core->dmra));
        bridge_call_meta_clear(&core->leg_ysf_dmr.call.netcall);
        modeconv_reset(core->mc_ysf_dmr);
        return 1;
    }
    if (tag == MODECONV_TAG_DATA) {
        uint8_t fn = (uint8_t)((core->leg_ysf_dmr.ysf_cnt - 1U) % (YSF_FICH_FT + 1U));
        uint8_t net = (uint8_t)((core->leg_ysf_dmr.ysf_cnt & 0x7FU) << 1);

        core_send_ysfd(core, YSF_FI_COMMUNICATIONS, YSF_FICH_FT, YSF_FICH_CM, fn, net,
                       payload, NULL, NULL);
        core->leg_ysf_dmr.ysf_cnt++;
        return 1;
    }
    return 0;
}

/* ---- connect-PTT (DMR login rising edge: TG 4000 optional clear + activate)
 * — per DMR destination slot, since each may have its own TG and its own
 * clear_dynamic_tg config (see media/core_echolink.c for the same fix and
 * the bug it closes: one shared TG fanned out to every DMR destination). */

static void core_connect_ptt_begin_stream(media_peer_slot_t *slot, int tg, int clearing)
{
    slot->cp_active = 1;
    slot->cp_phase = 0;
    slot->cp_voice_frames = 0;
    slot->cp_tg = tg;
    slot->cp_clearing = clearing ? 1 : 0;
    slot->dmr_tx_stream_id = bridge_new_stream_id();
    slot->dmr_tx_seq = 0;
    bridge_stamp_now(&slot->cp_start);
    LOG_DMR_INFO("DMR connect PTT start (TG %d, %d ms)%s [%.10s]\n",
                 tg, CONNECT_PTT_MS, clearing ? " [clear dynamic]" : "", slot->u.dmr.callsign);
}

/* Silent placeholder phase -- no TX, just waiting out a fixed delay before
 * the next real PTT. cp_tg/cp_clearing are stashed here as "what to send
 * once the wait ends" (core_connect_ptt_begin_stream reads them back). Used
 * for both the initial post-connect delay and the post-4000 gap. */
static void core_connect_ptt_begin_wait(media_peer_slot_t *slot, int phase, int next_tg, int next_clearing)
{
    slot->cp_active = 1;
    slot->cp_phase = phase;
    slot->cp_voice_frames = 0;
    slot->cp_tg = next_tg;
    slot->cp_clearing = next_clearing ? 1 : 0;
    bridge_stamp_now(&slot->cp_start);
}

static void core_connect_ptt_finish(media_core_t *core, media_peer_slot_t *slot)
{
    uint8_t slot_bit = core->dmr_slot_bit;
    peer_dmr_t *dmr = &slot->u.dmr;
    int ended_tg = slot->cp_tg > 0 ? slot->cp_tg : dmr->tg;
    int was_clearing = slot->cp_clearing;

    while ((slot->cp_voice_frames % 6) != 0) {
        uint8_t n = (uint8_t)(slot->cp_voice_frames % 6);
        core_dmr_tx_one(core, slot, (uint8_t)(slot_bit | n), DMR_SILENCE_DATA);
        slot->cp_voice_frames++;
    }
    core_dmr_tx_one(core, slot, (uint8_t)(slot_bit | (DMRD_FT_DATA_SYNC << 4) | DMRD_DTYPE_VTERM),
                    DMR_SILENCE_DATA);
    LOG_DMR_INFO("DMR connect PTT end (TG %d, %d voice frames) [%.10s]\n",
                 ended_tg, slot->cp_voice_frames, dmr->callsign);

    if (was_clearing && dmr->tg > 0) {
        core_connect_ptt_begin_wait(slot, 2, dmr->tg, 0);
        return;
    }
    slot->cp_active = 0;
    slot->cp_phase = 0;
    slot->cp_voice_frames = 0;
    slot->cp_tg = 0;
    slot->cp_clearing = 0;
}

static void core_ysf_dmr_abort_connect_ptt(media_core_t *core)
{
    int i;

    if (!core->bus)
        return;
    for (i = 0; i < core->bus->n_slots; i++) {
        media_peer_slot_t *slot = &core->bus->slots[i];

        if (slot->kind != MEDIA_PEER_DMR || !slot->cp_active)
            continue;
        /* Phase 1 is the only phase with voice actually on the air -- flush
         * it to a clean VTERM. Phases 0/2/3 (need-VHEAD/gap/pre-delay) have
         * sent no voice yet, so just drop the pending sequence. */
        if (slot->cp_phase == 1) {
            slot->cp_clearing = 0;
            core_connect_ptt_finish(core, slot);
        } else {
            slot->cp_active = 0;
            slot->cp_phase = 0;
            slot->cp_voice_frames = 0;
            slot->cp_tg = 0;
            slot->cp_clearing = 0;
        }
    }
}

static void core_start_connect_ptt(media_core_t *core, media_peer_slot_t *slot)
{
    peer_dmr_t *dmr = &slot->u.dmr;

    if (core->leg_ysf_dmr.phase != MEDIA_CALL_IDLE || slot->cp_active)
        return;
    if (dmr->tg <= 0)
        return;
    if (slot->clear_dynamic_tg)
        core_connect_ptt_begin_wait(slot, 3, DMR_CLEAR_DYNAMIC_TG, 1);
    else
        core_connect_ptt_begin_wait(slot, 3, dmr->tg, 0);
}

static void core_emit_connect_ptt(media_core_t *core, media_peer_slot_t *slot)
{
    uint8_t slot_bit = core->dmr_slot_bit;
    int i;

    if (!slot->cp_active)
        return;

    if (slot->cp_phase == 3) {
        if (bridge_ms_since(&slot->cp_start) >= CONNECT_PTT_START_DELAY_MS)
            core_connect_ptt_begin_stream(slot, slot->cp_tg, slot->cp_clearing);
        return;
    }
    if (slot->cp_phase == 2) {
        if (bridge_ms_since(&slot->cp_start) >= CONNECT_PTT_GAP_MS)
            core_connect_ptt_begin_stream(slot, slot->cp_tg, slot->cp_clearing);
        return;
    }
    if (slot->cp_phase == 0) {
        for (i = 0; i < 3; i++)
            core_dmr_tx_one(core, slot, (uint8_t)(slot_bit | (DMRD_FT_DATA_SYNC << 4) | DMRD_DTYPE_VHEAD), NULL);
        slot->cp_phase = 1;
        bridge_stamp_now(&slot->cp_start);
        return;
    }
    if (bridge_ms_since(&slot->cp_start) >= CONNECT_PTT_MS) {
        core_connect_ptt_finish(core, slot);
        return;
    }
    {
        uint8_t n = (uint8_t)(slot->cp_voice_frames % 6);
        uint8_t b15 = (uint8_t)(n == 0 ? (slot_bit | (DMRD_FT_VOICE_SYNC << 4)) : (slot_bit | n));
        core_dmr_tx_one(core, slot, b15, DMR_SILENCE_DATA);
        slot->cp_voice_frames++;
    }
}

/* DMR HBP login keepalive — independent of what else shares the bus (a pure
 * DMR-only or DMR-relay-only bus still needs it, not just YSF<->DMR). */
void core_ysf_dmr_poll_connect_ptt(media_core_t *core)
{
    int i;

    if (!core->bus)
        return;

    for (i = 0; i < core->bus->n_slots; i++) {
        media_peer_slot_t *slot = &core->bus->slots[i];
        int connected;

        if (slot->kind != MEDIA_PEER_DMR || !slot->open)
            continue;
        connected = peer_dmr_connected(&slot->u.dmr);
        if (connected && !slot->dmr_was_connected)
            core_start_connect_ptt(core, slot);
        if (!connected) {
            slot->cp_active = 0;
            slot->cp_phase = 0;
            slot->cp_voice_frames = 0;
            slot->cp_tg = 0;
            slot->cp_clearing = 0;
        }
        slot->dmr_was_connected = connected;

        if (slot->cp_active && bridge_ms_elapsed(&core->leg_ysf_dmr.last_dmr_tx, DMR_FRAME_MS))
            core_emit_connect_ptt(core, slot);
    }
}

static int core_any_connect_ptt_active(const media_core_t *core)
{
    int i;

    if (!core->bus)
        return 0;
    for (i = 0; i < core->bus->n_slots; i++) {
        if (core->bus->slots[i].kind == MEDIA_PEER_DMR && core->bus->slots[i].cp_active)
            return 1;
    }
    return 0;
}

/* ---- tick: pace ModeConv drain to the wire at DMR/YSF frame intervals ---- */

void core_ysf_dmr_tick(media_core_t *core)
{
    peer_dmr_t *dmr = media_peer_bus_primary_dmr(core->bus);
    peer_ysf_t *ysf = media_peer_bus_primary_ysf(core->bus);

    if (!dmr || !ysf || !peer_dmr_connected(dmr) || !peer_ysf_linked(ysf))
        return;

    if (!core_any_connect_ptt_active(core) && bridge_ms_elapsed(&core->leg_ysf_dmr.last_dmr_tx, DMR_FRAME_MS))
        core_emit_dmr_from_conv(core);

    if (bridge_ms_elapsed(&core->leg_ysf_dmr.last_ysf_tx, YSF_FRAME_MS))
        (void)core_emit_ysf_from_conv(core);
}

/* =====================================================================
 * YSF connect-PTT: once the reflector answers a connect/reconnect (after the
 * DG-ID activation burst), a short real transmission -- header, 0.5 s of
 * silence, terminator -- so the room registers the bridge. Paced per tick,
 * never blocking the loop; waits while any call holds the bus.
 * ===================================================================== */

#define YSF_CONNECT_PTT_FRAMES (CONNECT_PTT_MS / 100) /* V/D mode 2: 100 ms each */

static void core_ysf_cp_send(media_peer_slot_t *slot, uint8_t fi, uint8_t fn, uint8_t net_cnt)
{
    peer_ysf_t *ysf = &slot->u.ysf;
    bridge_call_meta_t meta;
    uint8_t csd1[20], csd2[20], silence[120];
    ysf_tx_args_t args;

    memset(&meta, ' ', sizeof(meta));
    memcpy(meta.net_src, ysf->callsign, BRIDGE_CALLSIGN_LEN);
    memcpy(meta.net_dst, "ALL", 3);
    args = (ysf_tx_args_t){
        .peer = ysf,
        .repeater_callsign = ysf->callsign,
        .meta = &meta,
        .last_tx = &slot->cp_last_tx,
        .dgid_cfg = ysf->dgid,
    };
    if (fi == YSF_FI_COMMUNICATIONS) {
        ysf_tx_silence_payload(silence);
        adapter_ysf_egress_ysfd(&args, fi, YSF_FICH_FT, YSF_FICH_CM, fn, net_cnt, silence, NULL, NULL);
        return;
    }
    ysf_tx_fill_csd(&meta, csd1, csd2);
    adapter_ysf_egress_ysfd(&args, fi, YSF_FICH_FT, YSF_FICH_CM, fn, net_cnt, NULL, csd1, csd2);
}

void core_ysf_poll_connect_ptt(media_core_t *core)
{
    int i;

    if (!core->bus)
        return;
    for (i = 0; i < core->bus->n_slots; i++) {
        media_peer_slot_t *slot = &core->bus->slots[i];
        int linked, n;

        if (slot->kind != MEDIA_PEER_YSF || !slot->open)
            continue;
        linked = peer_ysf_linked(&slot->u.ysf);
        if (linked && !slot->ysf_was_linked) {
            slot->cp_active = 1;
            slot->cp_phase = 0;
            slot->cp_voice_frames = 0;
            bridge_stamp_now(&slot->cp_start);
        }
        if (!linked)
            slot->cp_active = 0;
        slot->ysf_was_linked = linked;
        if (!slot->cp_active)
            continue;

        if (slot->cp_phase == 0) {
            if (bridge_ms_since(&slot->cp_start) < CONNECT_PTT_START_DELAY_MS
                || (core->router && media_router_active_ingress(core->router) >= 0))
                continue;
            LOG_YSF_INFO("YSF connect PTT start (DGID %u, %d ms) [%.10s]\n",
                         (unsigned)slot->u.ysf.dgid, CONNECT_PTT_MS, slot->u.ysf.callsign);
            core_ysf_cp_send(slot, YSF_FI_HEADER, 0, 0);
            slot->cp_phase = 1;
            continue;
        }
        if (!bridge_ms_elapsed(&slot->cp_last_tx, YSF_FRAME_MS))
            continue;
        n = slot->cp_voice_frames;
        if (n < YSF_CONNECT_PTT_FRAMES) {
            core_ysf_cp_send(slot, YSF_FI_COMMUNICATIONS, (uint8_t)(n % (YSF_FICH_FT + 1U)),
                             (uint8_t)(((n + 1) & 0x7F) << 1));
            slot->cp_voice_frames++;
            continue;
        }
        core_ysf_cp_send(slot, YSF_FI_TERMINATOR, 0, (uint8_t)(((n + 1) & 0x7F) << 1));
        slot->cp_active = 0;
        LOG_YSF_INFO("YSF connect PTT end [%.10s]\n", slot->u.ysf.callsign);
    }
}
