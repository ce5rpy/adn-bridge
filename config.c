/*
 * INI configuration loader for adn-bridge ([peer.*] bus model).
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "config.h"
#include "log.h"
#include "media/codec_plan.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void adn_bridge_config_init(adn_bridge_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->log_level = LOG_LEVEL_INFO;
    adn_bridge_aliases_cfg_init(&cfg->aliases);
}

int adn_bridge_config_enabled_peer_count(const adn_bridge_config_t *cfg)
{
    int i, n = 0;

    if (!cfg)
        return 0;
    for (i = 0; i < cfg->peer_count; i++) {
        if (cfg->peers[i].enabled)
            n++;
    }
    return n;
}

static int adn_bridge_config_count_peers(const adn_bridge_config_t *cfg,
                                         adn_bridge_peer_type_t type, int enabled_only)
{
    int i, n = 0;

    if (!cfg)
        return 0;
    for (i = 0; i < cfg->peer_count; i++) {
        if (!cfg->peers[i].type_set || cfg->peers[i].type != type)
            continue;
        if (enabled_only && !cfg->peers[i].enabled)
            continue;
        n++;
    }
    return n;
}

const adn_bridge_peer_t *adn_bridge_config_find_peer(const adn_bridge_config_t *cfg,
                                                       adn_bridge_peer_type_t type)
{
    int i;

    if (!cfg)
        return NULL;
    for (i = 0; i < cfg->peer_count; i++) {
        if (cfg->peers[i].enabled && cfg->peers[i].type_set
            && cfg->peers[i].type == type)
            return &cfg->peers[i];
    }
    return NULL;
}

const char *adn_bridge_layout_name(const adn_bridge_config_t *cfg)
{
    static char buf[80];
    int n_dmr, n_ysf, n_el, n_alsa, n_usrp;
    size_t off = 0;

    if (!cfg)
        return "unknown";
    n_dmr = adn_bridge_config_count_peers(cfg, ADN_BRIDGE_PEER_TYPE_DMR, 1);
    n_ysf = adn_bridge_config_count_peers(cfg, ADN_BRIDGE_PEER_TYPE_YSF, 1);
    n_el = adn_bridge_config_count_peers(cfg, ADN_BRIDGE_PEER_TYPE_ECHOLINK, 1);
    n_alsa = adn_bridge_config_count_peers(cfg, ADN_BRIDGE_PEER_TYPE_ALSA, 1);
    n_usrp = adn_bridge_config_count_peers(cfg, ADN_BRIDGE_PEER_TYPE_USRP, 1);
    buf[0] = '\0';
    if (n_dmr)
        off += snprintf(buf + off, sizeof(buf) - off, "%dx dmr", n_dmr);
    if (n_ysf)
        off += snprintf(buf + off, sizeof(buf) - off, "%s%dx ysf",
                         off ? " + " : "", n_ysf);
    if (n_el)
        off += snprintf(buf + off, sizeof(buf) - off, "%s%dx echolink",
                         off ? " + " : "", n_el);
    if (n_alsa)
        off += snprintf(buf + off, sizeof(buf) - off, "%s%dx alsa",
                         off ? " + " : "", n_alsa);
    if (n_usrp)
        off += snprintf(buf + off, sizeof(buf) - off, "%s%dx usrp",
                         off ? " + " : "", n_usrp);
    if (!off)
        return "no peers";
    return buf;
}

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    if (*s == 0)
        return s;
    char *end = s + strlen(s) - 1;
    while (end > s && isspace((unsigned char)*end))
        *end-- = '\0';
    return s;
}

static void set_str(char *dst, size_t dstlen, const char *val)
{
    size_t n;

    if (!val || !*val || !dst || dstlen == 0)
        return;
    n = strlen(val);
    if (n >= dstlen)
        n = dstlen - 1;
    memcpy(dst, val, n);
    dst[n] = '\0';
}

static void set_int(int *dst, const char *val)
{
    if (!val || !*val)
        return;
    *dst = atoi(val);
}

static void set_bool01(int *dst, const char *val)
{
    char buf[16];
    size_t i, n;

    if (!val || !*val || !dst)
        return;
    n = 0;
    for (i = 0; val[i] && n + 1 < sizeof(buf); i++) {
        if (!isspace((unsigned char)val[i]))
            buf[n++] = (char)tolower((unsigned char)val[i]);
    }
    buf[n] = '\0';
    if (strcmp(buf, "1") == 0 || strcmp(buf, "true") == 0 || strcmp(buf, "yes") == 0
        || strcmp(buf, "on") == 0)
        *dst = 1;
    else if (strcmp(buf, "0") == 0 || strcmp(buf, "false") == 0 || strcmp(buf, "no") == 0
             || strcmp(buf, "off") == 0)
        *dst = 0;
}

static void set_float(float *dst, const char *val)
{
    char *end = NULL;
    float v;

    if (!val || !*val || !dst)
        return;
    v = strtof(val, &end);
    if (end == val)
        return;
    *dst = v;
}

/* CSV tokens: console, console-timed, file, file-timed, null. Combinable
 * (e.g. "console,file-timed"); unknown tokens warn once and are ignored. */
static void parse_log_handlers(adn_bridge_log_output_t *lo, const char *val)
{
    char buf[128];
    char *tok, *save = NULL;

    if (!val || !*val)
        return;
    strncpy(buf, val, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    lo->handlers_set = 1;
    lo->console = 0;
    lo->console_timed = 0;
    lo->file = 0;
    lo->file_timed = 0;

    for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *t = trim(tok);
        size_t i;

        for (i = 0; t[i]; i++)
            t[i] = (char)tolower((unsigned char)t[i]);

        if (strcmp(t, "console") == 0) {
            lo->console = 1;
        } else if (strcmp(t, "console-timed") == 0) {
            lo->console = 1;
            lo->console_timed = 1;
        } else if (strcmp(t, "file") == 0) {
            lo->file = 1;
        } else if (strcmp(t, "file-timed") == 0) {
            lo->file = 1;
            lo->file_timed = 1;
        } else if (strcmp(t, "null") == 0) {
            /* explicit all-off — already zeroed above */
        } else if (t[0]) {
            LOG_WARNING("[log] unknown handlers token '%s', ignoring\n", t);
        }
    }
}

static void parse_directory_servers(adn_bridge_peer_el_t *el, const char *val)
{
    char buf[512];
    char *tok, *save = NULL;
    int n = 0;

    if (!val || !*val)
        return;
    strncpy(buf, val, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    for (tok = strtok_r(buf, ", \t", &save); tok && n < ADN_BRIDGE_EL_DIR_MAX;
         tok = strtok_r(NULL, ", \t", &save)) {
        set_str(el->directory_servers[n], sizeof(el->directory_servers[n]), tok);
        n++;
    }
    el->directory_server_count = n;
}

static void parse_callsign_list(const char *val, char list[][16], int *count)
{
    char buf[256];
    char *tok, *save = NULL;
    int n = 0;

    if (!val || !*val)
        return;
    strncpy(buf, val, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    for (tok = strtok_r(buf, ", \t", &save); tok && n < ADN_BRIDGE_EL_ALLOW_MAX;
         tok = strtok_r(NULL, ", \t", &save)) {
        set_str(list[n], 16, tok);
        n++;
    }
    *count = n;
}

/* Literal "\n" (backslash + 'n', two INI characters) becomes a real EchoLink
 * line separator ('\r') so welcome_text can be multi-line in a single INI
 * value. Any other backslash escape is left as-is (copied verbatim). */
static void parse_welcome_text(char *dst, size_t dstlen, const char *val)
{
    size_t o = 0;

    if (!val || !dst || dstlen == 0)
        return;
    for (; *val && o + 1 < dstlen; val++) {
        if (val[0] == '\\' && val[1] == 'n') {
            dst[o++] = '\r';
            val++;
        } else {
            dst[o++] = *val;
        }
    }
    dst[o] = '\0';
}

static int parse_peer_type(const char *val)
{
    if (!val || !*val)
        return -1;
    if (strcmp(val, "dmr") == 0)
        return ADN_BRIDGE_PEER_TYPE_DMR;
    if (strcmp(val, "ysf") == 0)
        return ADN_BRIDGE_PEER_TYPE_YSF;
    if (strcmp(val, "echolink") == 0 || strcmp(val, "el") == 0)
        return ADN_BRIDGE_PEER_TYPE_ECHOLINK;
    if (strcmp(val, "alsa") == 0)
        return ADN_BRIDGE_PEER_TYPE_ALSA;
    if (strcmp(val, "usrp") == 0)
        return ADN_BRIDGE_PEER_TYPE_USRP;
    return -1;
}

/* dmr/ysf/el/alsa share one union, so defaulting more than one of them here
 * would alias: a later block's writes silently clobber an earlier block's
 * fields at any overlapping byte offset (bit us for real once alsa's small
 * struct landed low enough to overlap dmr.freq/el.bind_addr/el.host). Only
 * ever default the union member matching p->type, once type is actually
 * known -- see apply_peer_type_defaults(), called right after type=. */
static void apply_peer_type_defaults(adn_bridge_peer_t *p)
{
    switch (p->type) {
    case ADN_BRIDGE_PEER_TYPE_DMR:
        p->u.dmr.log_level = -1;
        p->u.dmr.block_private = 1;
        set_str(p->u.dmr.freq, sizeof(p->u.dmr.freq), "000000000");
        break;
    case ADN_BRIDGE_PEER_TYPE_YSF:
        p->u.ysf.log_level = -1;
        break;
    case ADN_BRIDGE_PEER_TYPE_ECHOLINK:
        p->u.el.log_level = -1;
        p->u.el.vocoder_log_level = -1;
        p->u.el.vocoder_port = 2460;
        p->u.el.login_interval = 360;
        p->u.el.station_list_interval = 600;
        p->u.el.gain = 1.0f;
        p->u.el.max_inbound = 1;
        break;
    case ADN_BRIDGE_PEER_TYPE_ALSA:
        p->u.alsa.log_level = -1;
        p->u.alsa.gain = 1.0f;
        /* No ptt_type default -- required, like capture_device/playback_device
         * below, so a config never silently ends up VOX when the intent was
         * a hardware COR/PTT switch (or vice versa). */
        p->u.alsa.vox_threshold = 500;
        p->u.alsa.vox_hang_ms = 700;
        p->u.alsa.vox_attack_ms = 80;
        p->u.alsa.tx_cooldown_ms = 800;
        set_str(p->u.alsa.gpio_chip, sizeof(p->u.alsa.gpio_chip), "/dev/gpiochip0");
        p->u.alsa.cor_gpio = -1;
        p->u.alsa.cor_debounce_ms = 30;
        p->u.alsa.vocoder_log_level = -1;
        p->u.alsa.vocoder_port = 2461; /* distinct from EL's 2460 default -- separate instance */
        break;
    case ADN_BRIDGE_PEER_TYPE_USRP:
        p->u.usrp.log_level = -1;
        p->u.usrp.gain = 1.0f;
        p->u.usrp.vocoder_log_level = -1;
        p->u.usrp.vocoder_port = 2462;
        break;
    }
}

static adn_bridge_peer_t *find_or_add_peer(adn_bridge_config_t *cfg, const char *peer_name)
{
    int i;

    for (i = 0; i < cfg->peer_count; i++) {
        if (strcmp(cfg->peers[i].name, peer_name) == 0)
            return &cfg->peers[i];
    }
    if (cfg->peer_count >= ADN_BRIDGE_PEER_MAX)
        return NULL;
    i = cfg->peer_count++;
    memset(&cfg->peers[i], 0, sizeof(cfg->peers[i]));
    set_str(cfg->peers[i].name, sizeof(cfg->peers[i].name), peer_name);
    cfg->peers[i].enabled = 1;
    return &cfg->peers[i];
}

static int is_vocoder_peer_key(const char *key)
{
    return strcmp(key, "vocoder_host") == 0 || strcmp(key, "vocoder_port") == 0
           || strcmp(key, "vocoder_log_level") == 0 || strcmp(key, "vocoder_log") == 0
           || strcmp(key, "vocoder_backend") == 0 || strcmp(key, "vocoder") == 0;
}

static int parse_vocoder_backend(const char *val)
{
    if (strcmp(val, "remote") == 0)
        return ADN_BRIDGE_VOCODER_REMOTE;
    if (strcmp(val, "mbelib") == 0)
        return ADN_BRIDGE_VOCODER_MBELIB;
    return -1;
}

static void apply_peer_dmr_key(adn_bridge_peer_dmr_t *d, const char *key, const char *val)
{
    if (strcmp(key, "source_id") == 0) {
        set_int(&d->source_id, val);
        return;
    }
    if (strcmp(key, "host") == 0)
        set_str(d->host, sizeof(d->host), val);
    else if (strcmp(key, "port") == 0)
        set_int(&d->port, val);
    else if (strcmp(key, "callsign") == 0)
        set_str(d->callsign, sizeof(d->callsign), val);
    else if (strcmp(key, "dmrid") == 0)
        set_int(&d->dmrid, val);
    else if (strcmp(key, "description") == 0)
        set_str(d->description, sizeof(d->description), val);
    else if (strcmp(key, "location") == 0)
        set_str(d->location, sizeof(d->location), val);
    else if (strcmp(key, "freq") == 0)
        set_str(d->freq, sizeof(d->freq), val);
    else if (strcmp(key, "options") == 0)
        set_str(d->options, sizeof(d->options), val);
    else if (strcmp(key, "password") == 0 || strcmp(key, "passphrase") == 0)
        set_str(d->password, sizeof(d->password), val);
    else if (strcmp(key, "tg") == 0)
        set_int(&d->tg, val);
    else if (strcmp(key, "clear_dynamic_tg") == 0)
        set_bool01(&d->clear_dynamic_tg, val);
    else if (strcmp(key, "block_private") == 0)
        set_bool01(&d->block_private, val);
    else if (strcmp(key, "log_level") == 0 || strcmp(key, "log") == 0)
        d->log_level = (int)log_level_from_string(val);
}

static void apply_peer_ysf_key(adn_bridge_peer_ysf_t *y, const char *key, const char *val)
{
    if (strcmp(key, "host") == 0)
        set_str(y->host, sizeof(y->host), val);
    else if (strcmp(key, "port") == 0)
        set_int(&y->port, val);
    else if (strcmp(key, "callsign") == 0)
        set_str(y->callsign, sizeof(y->callsign), val);
    else if (strcmp(key, "dgid") == 0)
        set_int(&y->dgid, val);
    else if (strcmp(key, "log_level") == 0 || strcmp(key, "log") == 0)
        y->log_level = (int)log_level_from_string(val);
}

static void apply_peer_el_key(adn_bridge_peer_el_t *el, const char *key, const char *val)
{
    if (strcmp(key, "callsign") == 0)
        set_str(el->callsign, sizeof(el->callsign), val);
    else if (strcmp(key, "password") == 0)
        set_str(el->password, sizeof(el->password), val);
    else if (strcmp(key, "bind_addr") == 0)
        set_str(el->bind_addr, sizeof(el->bind_addr), val);
    else if (strcmp(key, "host") == 0)
        set_str(el->host, sizeof(el->host), val);
    else if (strcmp(key, "qth") == 0)
        set_str(el->qth, sizeof(el->qth), val);
    else if (strcmp(key, "email") == 0)
        set_str(el->email, sizeof(el->email), val);
    else if (strcmp(key, "directory_servers") == 0)
        parse_directory_servers(el, val);
    else if (strcmp(key, "max_inbound") == 0)
        set_int(&el->max_inbound, val);
    else if (strcmp(key, "allowed_callsigns") == 0)
        parse_callsign_list(val, el->allowed_callsigns, &el->allowed_callsign_count);
    else if (strcmp(key, "blocked_callsigns") == 0)
        parse_callsign_list(val, el->blocked_callsigns, &el->blocked_callsign_count);
    else if (strcmp(key, "welcome_text") == 0)
        parse_welcome_text(el->welcome_text, sizeof(el->welcome_text), val);
    else if (strcmp(key, "login_interval") == 0 || strcmp(key, "LoginInterval") == 0)
        set_int(&el->login_interval, val);
    else if (strcmp(key, "station_list_interval") == 0
             || strcmp(key, "StationListInterval") == 0)
        set_int(&el->station_list_interval, val);
    else if (strcmp(key, "gain") == 0)
        set_float(&el->gain, val);
    else if (strcmp(key, "proxy_server") == 0 || strcmp(key, "PROXY_SERVER") == 0)
        set_str(el->proxy_server, sizeof(el->proxy_server), val);
    else if (strcmp(key, "proxy_port") == 0 || strcmp(key, "PROXY_PORT") == 0)
        set_int(&el->proxy_port, val);
    else if (strcmp(key, "proxy_password") == 0 || strcmp(key, "PROXY_PASSWORD") == 0)
        set_str(el->proxy_password, sizeof(el->proxy_password), val);
    else if (strcmp(key, "vocoder_host") == 0)
        set_str(el->vocoder_host, sizeof(el->vocoder_host), val);
    else if (strcmp(key, "vocoder_port") == 0)
        set_int(&el->vocoder_port, val);
    else if (strcmp(key, "vocoder_log_level") == 0 || strcmp(key, "vocoder_log") == 0)
        el->vocoder_log_level = (int)log_level_from_string(val);
    else if (strcmp(key, "log_level") == 0 || strcmp(key, "log") == 0)
        el->log_level = (int)log_level_from_string(val);
}

static void apply_peer_usrp_key(adn_bridge_peer_usrp_t *u, const char *key, const char *val)
{
    if (strcmp(key, "listen") == 0)
        set_str(u->listen, sizeof(u->listen), val);
    else if (strcmp(key, "remote") == 0)
        set_str(u->remote, sizeof(u->remote), val);
    else if (strcmp(key, "gain") == 0)
        set_float(&u->gain, val);
    else if (strcmp(key, "vocoder_host") == 0)
        set_str(u->vocoder_host, sizeof(u->vocoder_host), val);
    else if (strcmp(key, "vocoder_port") == 0)
        set_int(&u->vocoder_port, val);
    else if (strcmp(key, "vocoder_log_level") == 0 || strcmp(key, "vocoder_log") == 0)
        u->vocoder_log_level = (int)log_level_from_string(val);
    else if (strcmp(key, "log_level") == 0 || strcmp(key, "log") == 0)
        u->log_level = (int)log_level_from_string(val);
}

static void apply_peer_alsa_key(adn_bridge_peer_alsa_t *a, const char *key, const char *val)
{
    if (strcmp(key, "capture_device") == 0)
        set_str(a->capture_device, sizeof(a->capture_device), val);
    else if (strcmp(key, "playback_device") == 0)
        set_str(a->playback_device, sizeof(a->playback_device), val);
    else if (strcmp(key, "gain") == 0)
        set_float(&a->gain, val);
    else if (strcmp(key, "vox_threshold") == 0)
        set_int(&a->vox_threshold, val);
    else if (strcmp(key, "vox_hang_ms") == 0)
        set_int(&a->vox_hang_ms, val);
    else if (strcmp(key, "vox_attack_ms") == 0)
        set_int(&a->vox_attack_ms, val);
    else if (strcmp(key, "tx_cooldown_ms") == 0)
        set_int(&a->tx_cooldown_ms, val);
    else if (strcmp(key, "ptt_type") == 0)
        set_str(a->ptt_type, sizeof(a->ptt_type), val);
    else if (strcmp(key, "gpio_chip") == 0)
        set_str(a->gpio_chip, sizeof(a->gpio_chip), val);
    else if (strcmp(key, "cor_gpio") == 0)
        set_int(&a->cor_gpio, val);
    else if (strcmp(key, "cor_active") == 0)
        a->cor_active_low = (val && strcmp(val, "low") == 0) ? 1 : 0;
    else if (strcmp(key, "cor_debounce_ms") == 0)
        set_int(&a->cor_debounce_ms, val);
    else if (strcmp(key, "vocoder_host") == 0)
        set_str(a->vocoder_host, sizeof(a->vocoder_host), val);
    else if (strcmp(key, "vocoder_port") == 0)
        set_int(&a->vocoder_port, val);
    else if (strcmp(key, "vocoder_log_level") == 0 || strcmp(key, "vocoder_log") == 0)
        a->vocoder_log_level = (int)log_level_from_string(val);
    else if (strcmp(key, "log_level") == 0 || strcmp(key, "log") == 0)
        a->log_level = (int)log_level_from_string(val);
}

static int apply_peer_key(adn_bridge_config_t *cfg, const char *peer_name,
                          const char *key, const char *val, const char *path,
                          int lineno, char *err, size_t errlen)
{
    adn_bridge_peer_t *p = find_or_add_peer(cfg, peer_name);
    int t;

    if (!p)
        return 0;
    if (strcmp(key, "type") == 0) {
        t = parse_peer_type(val);
        if (t < 0)
            return 0;
        if (p->type_set) {
            if ((int)p->type == t)
                return 0;
            snprintf(err, errlen, "%s:%d: [peer.%s] type set twice", path, lineno, peer_name);
            return -1;
        }
        p->type = (adn_bridge_peer_type_t)t;
        p->type_set = 1;
        apply_peer_type_defaults(p);
        return 0;
    }
    if (strcmp(key, "enabled") == 0) {
        set_bool01(&p->enabled, val);
        return 0;
    }
    if (is_vocoder_peer_key(key)) {
        if (!p->type_set) {
            snprintf(err, errlen, "%s:%d: [peer.%s] %s needs a type = line in the section",
                     path, lineno, peer_name, key);
            return -1;
        }
        if (p->type != ADN_BRIDGE_PEER_TYPE_ECHOLINK && p->type != ADN_BRIDGE_PEER_TYPE_ALSA &&
            p->type != ADN_BRIDGE_PEER_TYPE_USRP) {
            snprintf(err, errlen,
                     "%s:%d: [peer.%s] %s only allowed on echolink/alsa/usrp peers",
                     path, lineno, peer_name, key);
            return -1;
        }
        if (strcmp(key, "vocoder") == 0) {
            snprintf(err, errlen,
                     "%s:%d: [peer.%s] use vocoder_host/vocoder_port (not vocoder=)",
                     path, lineno, peer_name);
            return -1;
        }
        if (strcmp(key, "vocoder_backend") == 0) {
            int b = parse_vocoder_backend(val);

            if (b < 0) {
                snprintf(err, errlen, "%s:%d: [peer.%s] vocoder_backend must be remote or mbelib",
                         path, lineno, peer_name);
                return -1;
            }
            if (p->type == ADN_BRIDGE_PEER_TYPE_ECHOLINK)
                p->u.el.vocoder_backend = (adn_bridge_vocoder_backend_t)b;
            else if (p->type == ADN_BRIDGE_PEER_TYPE_USRP)
                p->u.usrp.vocoder_backend = (adn_bridge_vocoder_backend_t)b;
            else
                p->u.alsa.vocoder_backend = (adn_bridge_vocoder_backend_t)b;
            return 0;
        }
        if (p->type == ADN_BRIDGE_PEER_TYPE_ECHOLINK)
            apply_peer_el_key(&p->u.el, key, val);
        else if (p->type == ADN_BRIDGE_PEER_TYPE_USRP)
            apply_peer_usrp_key(&p->u.usrp, key, val);
        else
            apply_peer_alsa_key(&p->u.alsa, key, val);
        return 0;
    }
    if (!p->type_set) {
        snprintf(err, errlen, "%s:%d: [peer.%s] %s needs a type = line in the section",
                 path, lineno, peer_name, key);
        return -1;
    }
    if (p->type == ADN_BRIDGE_PEER_TYPE_DMR)
        apply_peer_dmr_key(&p->u.dmr, key, val);
    else if (p->type == ADN_BRIDGE_PEER_TYPE_YSF)
        apply_peer_ysf_key(&p->u.ysf, key, val);
    else if (p->type == ADN_BRIDGE_PEER_TYPE_ECHOLINK)
        apply_peer_el_key(&p->u.el, key, val);
    else if (p->type == ADN_BRIDGE_PEER_TYPE_ALSA)
        apply_peer_alsa_key(&p->u.alsa, key, val);
    else if (p->type == ADN_BRIDGE_PEER_TYPE_USRP)
        apply_peer_usrp_key(&p->u.usrp, key, val);
    return 0;
}

static int apply_key(adn_bridge_config_t *cfg, const char *section, const char *key,
                     const char *val, const char *path, int lineno, char *err,
                     size_t errlen)
{
    if (!section || !key)
        return 0;

    if (strncmp(section, "peer.", 5) == 0) {
        return apply_peer_key(cfg, section + 5, key, val, path, lineno, err,
                              errlen);
    }
    if (strncmp(section, "vocoder", 7) == 0) {
        snprintf(err, errlen,
                 "%s:%d: set vocoder_host/vocoder_port under [peer.*] (not [vocoder])",
                 path, lineno);
        return -1;
    }
    if (strcmp(section, "aliases") == 0) {
        if (strcmp(key, "try_download") == 0)
            ;
        else if (strcmp(key, "stale_minutes") == 0)
            set_int(&cfg->aliases.stale_minutes, val);
        else if (strcmp(key, "stale_days") == 0) {
            set_int(&cfg->aliases.stale_minutes, val);
            cfg->aliases.stale_minutes *= 24 * 60;
        } else if (strcmp(key, "reload_minutes") == 0)
            set_int(&cfg->aliases.reload_minutes, val);
        else if (strcmp(key, "data_dir") == 0)
            set_str(cfg->aliases.data_dir, sizeof(cfg->aliases.data_dir), val);
        else if (strcmp(key, "subscriber_file") == 0)
            set_str(cfg->aliases.subscriber_file, sizeof(cfg->aliases.subscriber_file), val);
        else if (strcmp(key, "subscriber_url") == 0)
            set_str(cfg->aliases.subscriber_url, sizeof(cfg->aliases.subscriber_url), val);
        else if (strcmp(key, "local_subscriber_file") == 0)
            set_str(cfg->aliases.local_subscriber_file,
                    sizeof(cfg->aliases.local_subscriber_file), val);
        else if (strcmp(key, "checksum_file") == 0)
            set_str(cfg->aliases.checksum_file, sizeof(cfg->aliases.checksum_file), val);
        else if (strcmp(key, "checksum_url") == 0)
            set_str(cfg->aliases.checksum_url, sizeof(cfg->aliases.checksum_url), val);
        return 0;
    }
    if (strcmp(section, "log") == 0) {
        if (strcmp(key, "level") == 0)
            cfg->log_level = log_level_from_string(val);
        else if (strcmp(key, "handlers") == 0)
            parse_log_handlers(&cfg->log_output, val);
        else if (strcmp(key, "file") == 0)
            set_str(cfg->log_output.file_path, sizeof(cfg->log_output.file_path), val);
        return 0;
    }
    return 0;
}

static void finalize_el_peer(adn_bridge_peer_el_t *el)
{
    int i;

    if (el->directory_server_count == 0) {
        static const char *defs[] = {
            "server1.echolink.org", "server2.echolink.org",
            "server3.echolink.org", "server4.echolink.org"
        };
        for (i = 0; i < 4; i++)
            set_str(el->directory_servers[i], sizeof(el->directory_servers[i]), defs[i]);
        el->directory_server_count = 4;
    }
    if (el->proxy_server[0]) {
        if (el->proxy_port <= 0)
            el->proxy_port = 8100;
        if (!el->proxy_password[0])
            set_str(el->proxy_password, sizeof(el->proxy_password), "PUBLIC");
    }
}

static void finalize_peers(adn_bridge_config_t *cfg)
{
    int i;

    for (i = 0; i < cfg->peer_count; i++) {
        if (cfg->peers[i].type_set && cfg->peers[i].type == ADN_BRIDGE_PEER_TYPE_ECHOLINK)
            finalize_el_peer(&cfg->peers[i].u.el);
        if (cfg->peers[i].type_set && cfg->peers[i].type == ADN_BRIDGE_PEER_TYPE_DMR
            && strcmp(cfg->peers[i].u.dmr.options, "\"\"") == 0)
            cfg->peers[i].u.dmr.options[0] = '\0';
    }
}

void adn_bridge_config_apply_log_levels(const adn_bridge_config_t *cfg)
{
    log_level_t def = cfg->log_level;
    int i;

    log_set_channel_level(LOG_CH_APP, def);
    log_set_channel_level(LOG_CH_VOCODER, def);
    log_set_channel_level(LOG_CH_DMR, def);
    log_set_channel_level(LOG_CH_YSF, def);
    log_set_channel_level(LOG_CH_ECHOLINK, def);
    log_set_channel_level(LOG_CH_ALSA, def);

    for (i = 0; i < cfg->peer_count; i++) {
        const adn_bridge_peer_t *p = &cfg->peers[i];
        log_level_t lv = def;

        if (!p->enabled || !p->type_set)
            continue;
        if (p->type == ADN_BRIDGE_PEER_TYPE_ECHOLINK && p->u.el.vocoder_log_level >= 0)
            log_set_channel_level(LOG_CH_VOCODER,
                                  (log_level_t)p->u.el.vocoder_log_level);
        if (p->type == ADN_BRIDGE_PEER_TYPE_ALSA && p->u.alsa.vocoder_log_level >= 0)
            log_set_channel_level(LOG_CH_VOCODER,
                                  (log_level_t)p->u.alsa.vocoder_log_level);
        if (p->type == ADN_BRIDGE_PEER_TYPE_USRP && p->u.usrp.vocoder_log_level >= 0)
            log_set_channel_level(LOG_CH_VOCODER,
                                  (log_level_t)p->u.usrp.vocoder_log_level);
        if (p->type == ADN_BRIDGE_PEER_TYPE_DMR && p->u.dmr.log_level >= 0)
            lv = (log_level_t)p->u.dmr.log_level;
        else if (p->type == ADN_BRIDGE_PEER_TYPE_YSF && p->u.ysf.log_level >= 0)
            lv = (log_level_t)p->u.ysf.log_level;
        else if (p->type == ADN_BRIDGE_PEER_TYPE_ECHOLINK && p->u.el.log_level >= 0)
            lv = (log_level_t)p->u.el.log_level;
        else if (p->type == ADN_BRIDGE_PEER_TYPE_ALSA && p->u.alsa.log_level >= 0)
            lv = (log_level_t)p->u.alsa.log_level;
        else if (p->type == ADN_BRIDGE_PEER_TYPE_USRP && p->u.usrp.log_level >= 0)
            lv = (log_level_t)p->u.usrp.log_level;

        if (p->type == ADN_BRIDGE_PEER_TYPE_DMR)
            log_set_channel_level(LOG_CH_DMR, lv);
        else if (p->type == ADN_BRIDGE_PEER_TYPE_YSF)
            log_set_channel_level(LOG_CH_YSF, lv);
        else if (p->type == ADN_BRIDGE_PEER_TYPE_ECHOLINK)
            log_set_channel_level(LOG_CH_ECHOLINK, lv);
        else if (p->type == ADN_BRIDGE_PEER_TYPE_ALSA)
            log_set_channel_level(LOG_CH_ALSA, lv);
        else if (p->type == ADN_BRIDGE_PEER_TYPE_USRP)
            log_set_channel_level(LOG_CH_USRP, lv);
    }
}

void adn_bridge_config_apply_log_output(const adn_bridge_config_t *cfg)
{
    const adn_bridge_log_output_t *lo = &cfg->log_output;
    log_output_cfg_t out;

    memset(&out, 0, sizeof(out));
    if (lo->handlers_set) {
        out.console = lo->console;
        out.console_timed = lo->console_timed;
        out.file = lo->file;
        out.file_timed = lo->file_timed;
    } else {
        out.console = 1;
        out.console_timed = log_auto_detect_console_timed();
    }
    if (out.file && !lo->file_path[0]) {
        LOG_ERROR("[log] file handler requested but file= not set; disabling file sink\n");
        out.file = 0;
    } else if (out.file) {
        set_str(out.file_path, sizeof(out.file_path), lo->file_path);
    }
    log_init(&out);
}

/* types_only: apply just the [peer.*] type= lines. Type defaults the union
 * member (apply_peer_type_defaults), so every type must be known before any
 * other key of its section is applied; a first pass makes key order free. */
static int parse_config_file(FILE *fp, const char *path, adn_bridge_config_t *cfg,
                             int types_only, char *err, size_t errlen)
{
    char line[512];
    char section[64] = "";
    int lineno = 0;

    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        char *key, *val, *eq;

        lineno++;
        p = trim(p);
        if (*p == 0 || *p == '#' || *p == ';')
            continue;
        if (*p == '[') {
            char *end = strchr(p, ']');
            if (!end) {
                snprintf(err, errlen, "%s:%d: malformed section", path, lineno);
                return -1;
            }
            *end = '\0';
            strncpy(section, p + 1, sizeof(section) - 1);
            section[sizeof(section) - 1] = '\0';
            continue;
        }
        eq = strchr(p, '=');
        if (!eq) {
            snprintf(err, errlen, "%s:%d: expected key=value", path, lineno);
            return -1;
        }
        *eq = '\0';
        key = trim(p);
        val = trim(eq + 1);
        if (types_only && !(strncmp(section, "peer.", 5) == 0 && strcmp(key, "type") == 0))
            continue;
        if (apply_key(cfg, section, key, val, path, lineno, err, errlen) != 0)
            return -1;
    }
    return 0;
}

int adn_bridge_config_load(const char *path, adn_bridge_config_t *cfg, char *err, size_t errlen)
{
    FILE *fp;
    int rc;

    adn_bridge_config_init(cfg);

    fp = fopen(path, "r");
    if (!fp) {
        snprintf(err, errlen, "cannot open config: %s", path);
        return -1;
    }
    rc = parse_config_file(fp, path, cfg, 1, err, errlen);
    if (rc == 0) {
        rewind(fp);
        rc = parse_config_file(fp, path, cfg, 0, err, errlen);
    }
    fclose(fp);
    if (rc == 0)
        finalize_peers(cfg);
    return rc;
}

static int validate_peer_dmr(const adn_bridge_peer_t *p, char *err, size_t errlen)
{
    const adn_bridge_peer_dmr_t *d = &p->u.dmr;

    if (!d->callsign[0]) {
        snprintf(err, errlen, "[peer.%s] missing callsign", p->name);
        return -1;
    }
    if (d->dmrid <= 0) {
        snprintf(err, errlen, "[peer.%s] missing dmrid", p->name);
        return -1;
    }
    if (!d->password[0]) {
        snprintf(err, errlen, "[peer.%s] missing password", p->name);
        return -1;
    }
    if (!d->host[0] || d->port <= 0) {
        snprintf(err, errlen, "[peer.%s] missing host/port", p->name);
        return -1;
    }
    if (d->tg <= 0) {
        snprintf(err, errlen, "[peer.%s] missing tg", p->name);
        return -1;
    }
    return 0;
}

static int validate_peer_ysf(const adn_bridge_peer_t *p, char *err, size_t errlen)
{
    const adn_bridge_peer_ysf_t *y = &p->u.ysf;

    if (!y->host[0] || y->port <= 0) {
        snprintf(err, errlen, "[peer.%s] missing host/port", p->name);
        return -1;
    }
    if (y->dgid < 0 || y->dgid > 99) {
        snprintf(err, errlen, "[peer.%s] invalid dgid (0-99)", p->name);
        return -1;
    }
    if (!y->callsign[0]) {
        snprintf(err, errlen, "[peer.%s] missing callsign", p->name);
        return -1;
    }
    return 0;
}

static int validate_peer_el(const adn_bridge_peer_t *p, char *err, size_t errlen)
{
    const adn_bridge_peer_el_t *el = &p->u.el;

    if (!el->callsign[0]) {
        snprintf(err, errlen, "[peer.%s] missing callsign", p->name);
        return -1;
    }
    if (!el->password[0]) {
        snprintf(err, errlen, "[peer.%s] missing password", p->name);
        return -1;
    }
    if (el->proxy_server[0]) {
        if (el->proxy_port <= 0) {
            snprintf(err, errlen, "[peer.%s] invalid proxy_port", p->name);
            return -1;
        }
    } else if (!el->bind_addr[0]) {
        snprintf(err, errlen, "[peer.%s] missing bind_addr", p->name);
        return -1;
    }
    if (el->gain <= 0.0f || el->gain > 4.0f) {
        snprintf(err, errlen, "[peer.%s] invalid gain (0 < gain <= 4)", p->name);
        return -1;
    }
    if (el->max_inbound < 0) {
        snprintf(err, errlen, "[peer.%s] invalid max_inbound (must be >= 0)", p->name);
        return -1;
    }
    return 0;
}

static int validate_peer_usrp(const adn_bridge_peer_t *p, char *err, size_t errlen)
{
    const adn_bridge_peer_usrp_t *u = &p->u.usrp;

    if (!u->listen[0]) {
        snprintf(err, errlen, "[peer.%s] missing listen (port or host:port)", p->name);
        return -1;
    }
    if (!u->remote[0] || !strchr(u->remote, ':')) {
        snprintf(err, errlen, "[peer.%s] missing remote (host:port)", p->name);
        return -1;
    }
    if (u->gain <= 0.0f || u->gain > 4.0f) {
        snprintf(err, errlen, "[peer.%s] invalid gain (0 < gain <= 4)", p->name);
        return -1;
    }
    return 0;
}

static int validate_peer_alsa(const adn_bridge_peer_t *p, char *err, size_t errlen)
{
    const adn_bridge_peer_alsa_t *a = &p->u.alsa;

    if (!a->capture_device[0]) {
        snprintf(err, errlen, "[peer.%s] missing capture_device", p->name);
        return -1;
    }
    if (!a->playback_device[0]) {
        snprintf(err, errlen, "[peer.%s] missing playback_device", p->name);
        return -1;
    }
    if (a->gain <= 0.0f || a->gain > 4.0f) {
        snprintf(err, errlen, "[peer.%s] invalid gain (0 < gain <= 4)", p->name);
        return -1;
    }
    if (a->vox_threshold < 0) {
        snprintf(err, errlen, "[peer.%s] invalid vox_threshold (must be >= 0)", p->name);
        return -1;
    }
    if (a->vox_hang_ms <= 0 || a->vox_attack_ms <= 0 || a->tx_cooldown_ms <= 0) {
        snprintf(err, errlen,
                 "[peer.%s] vox_hang_ms/vox_attack_ms/tx_cooldown_ms must be > 0", p->name);
        return -1;
    }
    if (!a->ptt_type[0]) {
        snprintf(err, errlen, "[peer.%s] missing ptt_type (vox or gpio)", p->name);
        return -1;
    }
    if (strcmp(a->ptt_type, "vox") != 0 && strcmp(a->ptt_type, "gpio") != 0) {
        snprintf(err, errlen, "[peer.%s] ptt_type must be vox or gpio", p->name);
        return -1;
    }
    if (strcmp(a->ptt_type, "gpio") == 0) {
        if (a->cor_gpio < 0) {
            snprintf(err, errlen, "[peer.%s] ptt_type=gpio needs cor_gpio", p->name);
            return -1;
        }
        if (!a->gpio_chip[0]) {
            snprintf(err, errlen, "[peer.%s] ptt_type=gpio needs gpio_chip", p->name);
            return -1;
        }
        if (a->cor_debounce_ms < 0) {
            snprintf(err, errlen, "[peer.%s] invalid cor_debounce_ms (must be >= 0)", p->name);
            return -1;
        }
    }
    return 0;
}

/* Any PCM-native peer (EchoLink, ALSA, ...) needs its OWN vocoder connection
 * when the layout needs one -- see media/core_pcm_bridge.c's design notes on
 * why two such peers must never share one vocoder_t. */
static int validate_pcm_vocoder_when_needed(const adn_bridge_config_t *cfg,
                                            char *err, size_t errlen)
{
    media_codec_plan_t plan;
    int i;

    if (media_codec_plan_from_config(cfg, &plan) != 0 || !plan.needs_vocoder)
        return 0;

    for (i = 0; i < cfg->peer_count; i++) {
        const adn_bridge_peer_t *p = &cfg->peers[i];
        adn_bridge_vocoder_backend_t backend;
        const char *host = NULL;
        int port = 0;

        if (!p->enabled)
            continue;
        if (p->type == ADN_BRIDGE_PEER_TYPE_ECHOLINK) {
            backend = p->u.el.vocoder_backend;
            host = p->u.el.vocoder_host;
            port = p->u.el.vocoder_port;
        } else if (p->type == ADN_BRIDGE_PEER_TYPE_ALSA) {
            backend = p->u.alsa.vocoder_backend;
            host = p->u.alsa.vocoder_host;
            port = p->u.alsa.vocoder_port;
        } else if (p->type == ADN_BRIDGE_PEER_TYPE_USRP) {
            backend = p->u.usrp.vocoder_backend;
            host = p->u.usrp.vocoder_host;
            port = p->u.usrp.vocoder_port;
        } else {
            continue;
        }
        if (backend == ADN_BRIDGE_VOCODER_MBELIB) {
            if (host[0]) {
                snprintf(err, errlen,
                         "[peer.%s] vocoder_host is for vocoder_backend = remote, not mbelib",
                         p->name);
                return -1;
            }
            continue;
        }
        if (!host[0]) {
            snprintf(err, errlen,
                     "[peer.%s] missing vocoder_host (PCM bridge required for this layout)",
                     p->name);
            return -1;
        }
        if (port <= 0) {
            snprintf(err, errlen, "[peer.%s] missing vocoder_port", p->name);
            return -1;
        }
    }
    return 0;
}

int adn_bridge_config_valid(const adn_bridge_config_t *cfg, char *err, size_t errlen)
{
    int i;

    if (!cfg->peer_count) {
        snprintf(err, errlen, "no [peer.*] stanzas defined");
        return -1;
    }
    if (adn_bridge_config_enabled_peer_count(cfg) < 2) {
        snprintf(err, errlen, "need at least two enabled [peer.*] entries");
        return -1;
    }

    for (i = 0; i < cfg->peer_count; i++) {
        const adn_bridge_peer_t *p = &cfg->peers[i];

        if (!p->enabled)
            continue;
        if (!p->type_set) {
            snprintf(err, errlen, "[peer.%s] missing type", p->name);
            return -1;
        }
        if (p->type == ADN_BRIDGE_PEER_TYPE_DMR && validate_peer_dmr(p, err, errlen) != 0)
            return -1;
        if (p->type == ADN_BRIDGE_PEER_TYPE_YSF && validate_peer_ysf(p, err, errlen) != 0)
            return -1;
        if (p->type == ADN_BRIDGE_PEER_TYPE_ECHOLINK && validate_peer_el(p, err, errlen) != 0)
            return -1;
        if (p->type == ADN_BRIDGE_PEER_TYPE_ALSA && validate_peer_alsa(p, err, errlen) != 0)
            return -1;
        if (p->type == ADN_BRIDGE_PEER_TYPE_USRP && validate_peer_usrp(p, err, errlen) != 0)
            return -1;
    }

    if (validate_pcm_vocoder_when_needed(cfg, err, errlen) != 0)
        return -1;

    return 0;
}
