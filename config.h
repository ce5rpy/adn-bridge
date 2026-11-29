/*
 * INI configuration types for adn-bridge.
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef ADN_BRIDGE_CONFIG_H
#define ADN_BRIDGE_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#include "log.h"
#include "aliases.h"

#define ADN_BRIDGE_PEER_MAX 16
#define ADN_BRIDGE_PEER_NAME_LEN 32
#define ADN_BRIDGE_EL_DIR_MAX 8
#define ADN_BRIDGE_EL_ALLOW_MAX 8

typedef enum {
    ADN_BRIDGE_PEER_TYPE_DMR = 0,
    ADN_BRIDGE_PEER_TYPE_YSF,
    ADN_BRIDGE_PEER_TYPE_ECHOLINK,
    ADN_BRIDGE_PEER_TYPE_ALSA,
    ADN_BRIDGE_PEER_TYPE_USRP,
} adn_bridge_peer_type_t;

typedef enum {
    ADN_BRIDGE_VOCODER_REMOTE = 0, /* DV3000 / AMBEServer at vocoder_host:vocoder_port */
    ADN_BRIDGE_VOCODER_MBELIB,     /* local mbelib-neo (WITH_MBELIB=1 builds) */
} adn_bridge_vocoder_backend_t;

typedef struct {
    char host[128];
    int port;
    char callsign[16];
    int dmrid;
    char description[20];
    char location[21];
    char freq[10]; /* RPTC announcement only, cosmetic; 9-digit Hz, e.g. "445000000".
                     * Used for both RX and TX fields -- this bridge has no duplex concept. */
    char options[128];
    char password[64];
    int tg;
    int clear_dynamic_tg;
    int block_private;   /* drop DMR unit (private) calls instead of relaying them */
    int source_id;       /* src id for audio with no talker id of its own (0 = dmrid) */
    int log_level; /* -1 = inherit [log] level= */
} adn_bridge_peer_dmr_t;

typedef struct {
    char host[128];
    int port;
    char callsign[16];
    int dgid;
    int log_level;
} adn_bridge_peer_ysf_t;

typedef struct {
    char callsign[16];
    char password[64];
    char bind_addr[64];
    char host[128];
    char qth[32];
    char email[64];
    char directory_servers[ADN_BRIDGE_EL_DIR_MAX][128];
    int directory_server_count;
    /* Inbound EchoLink connections (besides the configured outbound host=):
     * max_inbound = 0 disables accepting any (today's behavior); default 1.
     * allowed_callsigns is the authorization allow-list -- empty means no
     * inbound connection is ever authorized (no "open node" mode).
     * blocked_callsigns is checked first and always wins even if a callsign
     * is also in allowed_callsigns (explicit deny overrides allow, same
     * precedence as SvxLink's DROP/REJECT before ACCEPT). */
    int max_inbound;
    char allowed_callsigns[ADN_BRIDGE_EL_ALLOW_MAX][16];
    int allowed_callsign_count;
    char blocked_callsigns[ADN_BRIDGE_EL_ALLOW_MAX][16];
    int blocked_callsign_count;
    /* Free text appended to the inbound "connected users" roster blob (tlb
     * Banner convention) -- e.g. rules or a greeting. Literal "\n" in the
     * INI value becomes a real line break (EchoLink's '\r' line separator).
     * Empty = no banner, just the station list. */
    char welcome_text[512];
    int login_interval;
    int station_list_interval;
    float gain;
    char proxy_server[128];
    int proxy_port;
    char proxy_password[64];
    adn_bridge_vocoder_backend_t vocoder_backend;
    char vocoder_host[128];
    int vocoder_port;
    int vocoder_log_level; /* -1 = inherit [log] level= */
    int log_level;
} adn_bridge_peer_el_t;

/* Local ALSA sound-card peer. No period_frames/buffer_periods here -- the
 * bus always speaks CODEC_PCM_SAMPLES=160-sample frames, a fixed part of
 * the bus contract, so ALSA's own period/buffer sizing (peer_alsa.c's
 * snd_pcm_set_params) isn't something a config key should be able to change
 * without breaking that contract. No callsign or dmrid here either -- ALSA
 * carries no identity of its own at all; when it transmits to DMR/YSF,
 * media/core_pcm_bridge.c's identity fallback chain (which already exists
 * for the "no identity resolved" case) attributes the traffic to the
 * bridge's own [peer.dmr] callsign/dmrid. A peer this dumb shouldn't need
 * to be configured with a name just to move audio.
 *
 * ptt_type picks how peer_alsa.c decides "should the mic be on air right
 * now": "vox" (default) gates on the vox_* RMS state machine below; "gpio"
 * gates purely on a GPIO pin's level via libgpiod (WITH_GPIOD build) --
 * active means on-air, inactive means off-air, regardless of whether
 * there's any audio at all (a hardware COR/PTT switch, not software VOX).
 * The vox_* fields are ignored when ptt_type=gpio. */
typedef struct {
    char capture_device[64];
    char playback_device[64];
    float gain;
    char ptt_type[8];    /* "vox" (default) or "gpio" */
    int vox_threshold;
    int vox_hang_ms;
    int vox_attack_ms;
    int tx_cooldown_ms;
    char gpio_chip[32];  /* e.g. "/dev/gpiochip0" -- only used if ptt_type=gpio */
    int cor_gpio;        /* line offset on gpio_chip */
    int cor_active_low;  /* 0 = active-high (default), 1 = active-low */
    int cor_debounce_ms;
    /* Own vocoder connection -- never shared with another PCM-native peer's
     * (e.g. [peer.el]'s), see media/core_pcm_bridge.c's design notes. */
    adn_bridge_vocoder_backend_t vocoder_backend;
    char vocoder_host[128];
    int vocoder_port;
    int vocoder_log_level; /* -1 = inherit [log] level= */
    int log_level; /* -1 = inherit [log] level= */
} adn_bridge_peer_alsa_t;

/* USRP peer (AllStar chan_usrp / DVSwitch Analog_Bridge): PCM over UDP, PTT
 * from each packet's keyup flag. listen = "port" or "host:port" this bridge
 * binds; remote = "host:port" it sends to. */
typedef struct {
    char listen[64];
    char remote[64];
    float gain;
    adn_bridge_vocoder_backend_t vocoder_backend;
    char vocoder_host[128];
    int vocoder_port;
    int vocoder_log_level; /* -1 = inherit [log] level= */
    int log_level;         /* -1 = inherit [log] level= */
} adn_bridge_peer_usrp_t;

typedef struct {
    char name[ADN_BRIDGE_PEER_NAME_LEN];
    adn_bridge_peer_type_t type;
    int enabled;
    int type_set;
    union {
        adn_bridge_peer_dmr_t dmr;
        adn_bridge_peer_ysf_t ysf;
        adn_bridge_peer_el_t  el;
        adn_bridge_peer_alsa_t alsa;
        adn_bridge_peer_usrp_t usrp;
    } u;
} adn_bridge_peer_t;

/* [log] handlers=/file= — see docs/bridge.md's [log] section. handlers_set
 * distinguishes "omitted" (auto-detect console vs console-timed) from an
 * explicit `handlers = null` (both sinks off). */
typedef struct {
    int  handlers_set;
    int  console;
    int  console_timed;
    int  file;
    int  file_timed;
    char file_path[256];
} adn_bridge_log_output_t;

typedef struct {
    log_level_t log_level;
    adn_bridge_log_output_t log_output;
    adn_bridge_aliases_cfg_t aliases;
    int peer_count;
    adn_bridge_peer_t peers[ADN_BRIDGE_PEER_MAX];
} adn_bridge_config_t;

int adn_bridge_config_enabled_peer_count(const adn_bridge_config_t *cfg);
const adn_bridge_peer_t *adn_bridge_config_find_peer(const adn_bridge_config_t *cfg,
                                                     adn_bridge_peer_type_t type);

/* Descriptive peer-mix string for logs, e.g. "2x dmr + 1x ysf + 1x echolink". */
const char *adn_bridge_layout_name(const adn_bridge_config_t *cfg);

int adn_bridge_config_load(const char *path, adn_bridge_config_t *cfg, char *err, size_t errlen);
int adn_bridge_config_valid(const adn_bridge_config_t *cfg, char *err, size_t errlen);
void adn_bridge_config_apply_log_levels(const adn_bridge_config_t *cfg);
/* Resolves [log] handlers=/file= (or auto-detects when handlers= is omitted)
 * and calls log_init(). Call once, after adn_bridge_config_apply_log_levels. */
void adn_bridge_config_apply_log_output(const adn_bridge_config_t *cfg);

#endif
