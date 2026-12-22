/*
 * Subscriber alias load and lookup (ADN subscriber_ids.json).
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#define _GNU_SOURCE /* pthread_timedjoin_np */

#include "aliases.h"
#include "log.h"
#include "yyjson.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

/* Manifest key in file_checksums.json (same as new-adn-server / legacy). */
#define ALIAS_CHECKSUM_KEY_SUBSCRIBER "subscriber_ids"
#define BLAKE2B_HEX_LEN 128

/* Stale download lock: another instance may take over after this many seconds. */
#define ALIAS_DOWNLOAD_LOCK_STALE_SEC 300
/* Max wall time waiting for a peer before retrying/taking over. */
#define ALIAS_DOWNLOAD_WAIT_SEC 150
/* No growth of peer .tmp / target file → treat peer as stuck and bail. */
#define ALIAS_DOWNLOAD_IDLE_SEC 60
#define ALIAS_DOWNLOAD_POLL_MS 250
/* After a failed peer wait: base backoff + random ms so waiters do not collide. */
#define ALIAS_DOWNLOAD_RETRY_BASE_MS 1000
#define ALIAS_DOWNLOAD_RETRY_JITTER_MS 1000
/* Lock holder retries curl/validate this many times before giving up. */
#define ALIAS_DOWNLOAD_ATTEMPTS 3
/* Open-addressing load factor: grow when count >= cap * LOAD_NUM / LOAD_DEN. */
#define ALIAS_LOAD_NUM 7U
#define ALIAS_LOAD_DEN 10U
#define ALIAS_MIN_CAP 1024U

/* Contiguous open-addressing tables:
 *   id_tab  — every DMR ID → callsign (DMR→YSF; multi-ID callsigns all present)
 *   cs_tab  — callsign → primary ID (YSF→DMR; first file row, local overlay wins) */
typedef struct {
    int id; /* 0 = empty slot */
    char callsign[11];
} alias_id_slot_t;

typedef struct {
    char callsign[11]; /* "" = empty slot */
    int id;
} alias_cs_slot_t;

typedef struct {
    time_t subscriber_mtime; /* mtime of subscriber_file when last built */
    time_t local_mtime;      /* mtime of local_subscriber_file when last built */
    time_t last_mtime_check; /* last disk mtime poll (reload_minutes) */
    /* Wall-clock of last successful subscriber download this process.
     * Resets the stale_minutes countdown (0 = none this session). */
    time_t last_fetch_time;
} alias_stamp_t;

struct adn_bridge_aliases {
    alias_id_slot_t *id_tab;
    alias_cs_slot_t *cs_tab;
    size_t cap;   /* power of two; shared by both tables */
    size_t count; /* occupied id_tab slots (= distinct DMR IDs) */
    alias_stamp_t stamp;
};

static unsigned hash_str(const char *s)
{
    unsigned h = 5381U;
    while (*s)
        h = ((h << 5) + h) + (unsigned char)*s++;
    return h;
}

static unsigned hash_id(int id)
{
    return (unsigned)id * 2654435761U;
}

void adn_bridge_aliases_cfg_init(adn_bridge_aliases_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->stale_minutes = 24 * 60;
    cfg->reload_minutes = 15;
    strncpy(cfg->data_dir, "./data", sizeof(cfg->data_dir) - 1);
    strncpy(cfg->subscriber_file, "subscriber_ids.json", sizeof(cfg->subscriber_file) - 1);
    strncpy(cfg->subscriber_url, "https://servers.adn.systems/subscriber_ids.json",
            sizeof(cfg->subscriber_url) - 1);
    strncpy(cfg->local_subscriber_file, "local_subcriber_ids.json",
            sizeof(cfg->local_subscriber_file) - 1);
    strncpy(cfg->checksum_file, "file_checksums.json", sizeof(cfg->checksum_file) - 1);
    strncpy(cfg->checksum_url, "https://servers.adn.systems/file_checksums.json",
            sizeof(cfg->checksum_url) - 1);
}

static int file_stale(const char *path, int stale_minutes)
{
    struct stat st;

    if (stale_minutes <= 0)
        return 1;
    if (stat(path, &st) != 0)
        return 1;
    return (time(NULL) - st.st_mtime) >= (time_t)stale_minutes * 60;
}

/* Minutes remaining until path is considered stale (ceil). 0 if already stale/missing. */
static int minutes_until_stale(const char *path, int stale_minutes)
{
    struct stat st;
    time_t left;

    if (stale_minutes <= 0 || !path || !path[0])
        return 0;
    if (stat(path, &st) != 0)
        return 0;
    left = (time_t)stale_minutes * 60 - (time(NULL) - st.st_mtime);
    if (left <= 0)
        return 0;
    return (int)((left + 59) / 60);
}

static time_t file_mtime(const char *path)
{
    struct stat st;

    if (!path || !path[0] || stat(path, &st) != 0)
        return 0;
    return st.st_mtime;
}

static void aliases_record_mtimes(adn_bridge_aliases_t *a, const adn_bridge_aliases_cfg_t *cfg)
{
    char path[512];

    a->stamp.subscriber_mtime = 0;
    a->stamp.local_mtime = 0;
    if (cfg->subscriber_file[0]) {
        snprintf(path, sizeof(path), "%s/%s", cfg->data_dir, cfg->subscriber_file);
        a->stamp.subscriber_mtime = file_mtime(path);
    }
    if (cfg->local_subscriber_file[0]) {
        snprintf(path, sizeof(path), "%s/%s", cfg->data_dir, cfg->local_subscriber_file);
        a->stamp.local_mtime = file_mtime(path);
    }
    a->stamp.last_mtime_check = time(NULL);
}

/* 1 if on-disk subscriber/local JSON is newer than the last in-memory build.
 * If newer_name is non-NULL, copies the basename of the first newer file. */
static int aliases_disk_newer(const adn_bridge_aliases_cfg_t *cfg, const alias_stamp_t *st,
                              char *newer_name, size_t newer_name_len)
{
    char path[512];
    time_t mt;

    if (newer_name && newer_name_len)
        newer_name[0] = '\0';

    if (cfg->subscriber_file[0]) {
        snprintf(path, sizeof(path), "%s/%s", cfg->data_dir, cfg->subscriber_file);
        mt = file_mtime(path);
        if (mt > st->subscriber_mtime) {
            if (newer_name && newer_name_len)
                snprintf(newer_name, newer_name_len, "%s", cfg->subscriber_file);
            return 1;
        }
    }
    if (cfg->local_subscriber_file[0]) {
        snprintf(path, sizeof(path), "%s/%s", cfg->data_dir, cfg->local_subscriber_file);
        mt = file_mtime(path);
        if (mt > st->local_mtime) {
            if (newer_name && newer_name_len)
                snprintf(newer_name, newer_name_len, "%s", cfg->local_subscriber_file);
            return 1;
        }
    }
    return 0;
}

static void download_lock_path(char *out, size_t outlen, const char *dir, const char *file)
{
    /* State file: presence = download in progress. Contents: "pid started_at\n" */
    snprintf(out, outlen, "%s/.%s.download.lock", dir, file);
}

static off_t file_size_or(const char *path, off_t fallback)
{
    struct stat st;

    if (!path || !path[0] || stat(path, &st) != 0)
        return fallback;
    return st.st_size;
}

static int download_lock_stale(const char *lockpath)
{
    struct stat st;

    if (stat(lockpath, &st) != 0)
        return 1;
    return (time(NULL) - st.st_mtime) >= (time_t)ALIAS_DOWNLOAD_LOCK_STALE_SEC;
}

static int peer_download_active(const char *lockpath)
{
    return access(lockpath, F_OK) == 0 && !download_lock_stale(lockpath);
}

/* Read peer pid from lock state file. Returns 1 on success. */
static int read_download_lock_pid(const char *lockpath, int *pid_out)
{
    FILE *fp;
    int pid = 0;

    fp = fopen(lockpath, "r");
    if (!fp)
        return 0;
    if (fscanf(fp, "%d", &pid) != 1 || pid <= 0) {
        fclose(fp);
        return 0;
    }
    fclose(fp);
    if (pid_out)
        *pid_out = pid;
    return 1;
}

/* Returns 1 on success, 0 if a live peer holds the lock, -1 on error. */
static int try_acquire_download_lock(const char *lockpath)
{
    int fd;
    char buf[64];
    ssize_t n;

    if (access(lockpath, F_OK) == 0) {
        if (!download_lock_stale(lockpath))
            return 0;
        LOG_WARNING("aliases: removing stale download lock %s\n", lockpath);
        unlink(lockpath);
    }

    fd = open(lockpath, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0) {
        if (errno == EEXIST)
            return 0;
        LOG_WARNING("aliases: cannot create download lock %s: %s\n",
                    lockpath, strerror(errno));
        return -1;
    }
    snprintf(buf, sizeof(buf), "%d %ld\n", (int)getpid(), (long)time(NULL));
    n = write(fd, buf, strlen(buf));
    close(fd);
    if (n < 0) {
        unlink(lockpath);
        return -1;
    }
    return 1;
}

static void release_download_lock(const char *lockpath)
{
    unlink(lockpath);
}

static int still_own_download_lock(const char *lockpath)
{
    int pid = 0;

    if (!read_download_lock_pid(lockpath, &pid))
        return 0;
    return pid == (int)getpid();
}

/* Refresh lock mtime so waiters do not treat a retrying holder as stale. */
static void touch_download_lock(const char *lockpath)
{
    if (utime(lockpath, NULL) != 0)
        LOG_DEBUG("aliases: could not touch download lock %s: %s\n",
                  lockpath, strerror(errno));
}

/* 1000..1999 ms; mixes pid + clock + seq so concurrent waiters desynchronize. */
static unsigned download_retry_backoff_ms(void)
{
    static unsigned seq;
    unsigned mix = ((unsigned)getpid() * 1103515245u)
                 ^ ((unsigned)time(NULL) * 2654435761u)
                 ^ (++seq * 9973u);

    return (unsigned)ALIAS_DOWNLOAD_RETRY_BASE_MS
         + (mix % (unsigned)ALIAS_DOWNLOAD_RETRY_JITTER_MS);
}

static void sleep_download_retry_backoff(const char *file)
{
    unsigned ms = download_retry_backoff_ms();

    LOG_INFO("aliases: anti-collision backoff %u ms before retry of '%s'\n",
             ms, file);
    usleep((useconds_t)ms * 1000U);
}

/*
 * Wait while a peer holds the lock. Progress = growth of final file or peer .tmp
 * (path.<pid>.tmp). Idle with no growth → return -1 so caller can take over.
 * Returns 0 when path is readable after peer finishes.
 */
static int wait_for_peer_download(const char *lockpath, const char *path, const char *file)
{
    time_t now = time(NULL);
    time_t deadline = now + (time_t)ALIAS_DOWNLOAD_WAIT_SEC;
    time_t last_progress = now;
    off_t last_size = -1;
    int peer_pid = 0;
    char tmp[576];

    read_download_lock_pid(lockpath, &peer_pid);
    if (peer_pid > 0)
        snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, peer_pid);
    else
        tmp[0] = '\0';

    last_size = file_size_or(path, -1);
    if (tmp[0]) {
        off_t ts = file_size_or(tmp, -1);

        if (ts > last_size)
            last_size = ts;
    }

    if (peer_pid > 0)
        LOG_INFO("aliases: peer is downloading '%s' (pid %d), waiting "
                 "(watch size; idle %ds / max %ds)...\n",
                 file, peer_pid, ALIAS_DOWNLOAD_IDLE_SEC, ALIAS_DOWNLOAD_WAIT_SEC);
    else
        LOG_INFO("aliases: peer is downloading '%s', waiting "
                 "(watch size; idle %ds / max %ds)...\n",
                 file, ALIAS_DOWNLOAD_IDLE_SEC, ALIAS_DOWNLOAD_WAIT_SEC);

    while ((now = time(NULL)) < deadline) {
        off_t sz;

        if (!peer_download_active(lockpath)) {
            if (access(path, R_OK) == 0) {
                LOG_INFO("aliases: peer finished '%s'\n", file);
                return 0;
            }
            LOG_WARNING("aliases: peer lock gone but '%s' is missing "
                        "(download failed or crashed)\n",
                        file);
            return -1;
        }

        sz = file_size_or(path, -1);
        if (tmp[0]) {
            off_t ts = file_size_or(tmp, -1);

            if (ts > sz)
                sz = ts;
        }
        if (sz > last_size) {
            LOG_DEBUG("aliases: peer download '%s' progress %lld -> %lld bytes\n",
                      file, (long long)(last_size < 0 ? 0 : last_size),
                      (long long)sz);
            last_size = sz;
            last_progress = now;
            /* Growing transfer: allow wait up to lock-stale window. */
            if (deadline < last_progress + (time_t)ALIAS_DOWNLOAD_LOCK_STALE_SEC)
                deadline = last_progress + (time_t)ALIAS_DOWNLOAD_LOCK_STALE_SEC;
        } else if ((now - last_progress) >= (time_t)ALIAS_DOWNLOAD_IDLE_SEC) {
            LOG_WARNING("aliases: peer download of '%s' idle %d s (no size growth); "
                        "abandoning wait to take over or retry\n",
                        file, ALIAS_DOWNLOAD_IDLE_SEC);
            return -1;
        }

        usleep((useconds_t)ALIAS_DOWNLOAD_POLL_MS * 1000U);
    }

    if (!peer_download_active(lockpath) && access(path, R_OK) == 0) {
        LOG_INFO("aliases: peer finished '%s' (wait edge)\n", file);
        return 0;
    }
    if (download_lock_stale(lockpath)) {
        LOG_WARNING("aliases: peer download lock stale for '%s', taking over\n", file);
        return -1;
    }
    LOG_WARNING("aliases: timed out waiting for peer download of '%s'\n", file);
    return -1;
}

static char *read_file(const char *path, size_t *out_len);

/* Blake2b-512 hex digest (128 chars), same as Python hashlib.blake2b(). */
static int blake2b_hex_file(const char *path, char out_hex[BLAKE2B_HEX_LEN + 1])
{
    FILE *fp;
    EVP_MD_CTX *ctx;
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int mdlen = 0;
    char buf[4096];
    size_t n;
    unsigned i;

    out_hex[0] = '\0';
    fp = fopen(path, "rb");
    if (!fp)
        return -1;
    ctx = EVP_MD_CTX_new();
    if (!ctx) {
        fclose(fp);
        return -1;
    }
    if (EVP_DigestInit_ex(ctx, EVP_blake2b512(), NULL) != 1) {
        EVP_MD_CTX_free(ctx);
        fclose(fp);
        return -1;
    }
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        if (EVP_DigestUpdate(ctx, buf, n) != 1) {
            EVP_MD_CTX_free(ctx);
            fclose(fp);
            return -1;
        }
    }
    if (ferror(fp) || EVP_DigestFinal_ex(ctx, md, &mdlen) != 1 || mdlen != 64) {
        EVP_MD_CTX_free(ctx);
        fclose(fp);
        return -1;
    }
    EVP_MD_CTX_free(ctx);
    fclose(fp);
    for (i = 0; i < mdlen; i++)
        sprintf(out_hex + i * 2, "%02x", md[i]);
    out_hex[BLAKE2B_HEX_LEN] = '\0';
    return 0;
}

static int blake2b_matches(const char *path, const char *expected_hex)
{
    char got[BLAKE2B_HEX_LEN + 1];

    if (!expected_hex || !expected_hex[0])
        return 1;
    if (blake2b_hex_file(path, got) != 0)
        return 0;
    return strcmp(got, expected_hex) == 0;
}

/* Load expected blake2b for subscriber_ids from checksum JSON. Empty if absent. */
static void load_subscriber_checksum(const adn_bridge_aliases_cfg_t *cfg,
                                     char out_hex[BLAKE2B_HEX_LEN + 1])
{
    char path[512];
    char *data;
    size_t len;
    yyjson_doc *doc;
    yyjson_val *root, *val;

    out_hex[0] = '\0';
    if (!cfg || !cfg->checksum_file[0])
        return;
    snprintf(path, sizeof(path), "%s/%s", cfg->data_dir, cfg->checksum_file);
    if (access(path, R_OK) != 0)
        return;
    data = read_file(path, &len);
    if (!data)
        return;
    doc = yyjson_read_opts(data, len, 0, NULL, NULL);
    free(data);
    if (!doc)
        return;
    root = yyjson_doc_get_root(doc);
    val = yyjson_is_obj(root) ? yyjson_obj_get(root, ALIAS_CHECKSUM_KEY_SUBSCRIBER) : NULL;
    if (val && yyjson_is_str(val)) {
        const char *s = yyjson_get_str(val);
        if (s && strlen(s) == BLAKE2B_HEX_LEN)
            memcpy(out_hex, s, BLAKE2B_HEX_LEN + 1);
        else if (s)
            LOG_WARNING("aliases: checksum key '%s' has unexpected length\n",
                        ALIAS_CHECKSUM_KEY_SUBSCRIBER);
    }
    yyjson_doc_free(doc);
}

/* 0 = any JSON value; 1 = subscriber_ids shape (object with results[]). */
static int json_download_valid(const char *path, int subscriber_shape)
{
    char *data;
    size_t len;
    yyjson_doc *doc;
    yyjson_read_err err;
    yyjson_val *root;

    data = read_file(path, &len);
    if (!data || len == 0) {
        free(data);
        return 0;
    }
    doc = yyjson_read_opts(data, len, 0, NULL, &err);
    free(data);
    if (!doc) {
        LOG_WARNING("aliases: ignoring corrupt JSON %s (parse error at pos %zu: %s)\n",
                    path, (size_t)err.pos, err.msg);
        return 0;
    }
    root = yyjson_doc_get_root(doc);
    if (subscriber_shape) {
        yyjson_val *results = yyjson_is_obj(root) ? yyjson_obj_get(root, "results") : NULL;
        if (!results || !yyjson_is_arr(results)) {
            LOG_WARNING("aliases: ignoring corrupt JSON %s (missing results array)\n", path);
            yyjson_doc_free(doc);
            return 0;
        }
    }
    yyjson_doc_free(doc);
    return 1;
}

/* Returns 1 if a new file was written, 0 if skipped/unchanged, -1 on error.
 * validate: 0 = no JSON check, 1 = any JSON, 2 = subscriber_ids shape.
 * expected_blake2b: optional hex digest; if set, must match before rename.
 * Also re-downloads when the local file fails that checksum (even if not stale). */
extern char **environ;

static int mkdir_p(const char *dir)
{
    char buf[256];
    char *p;

    snprintf(buf, sizeof(buf), "%s", dir);
    for (p = buf + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(buf, 0755) != 0 && errno != EEXIST)
            return -1;
        *p = '/';
    }
    return mkdir(buf, 0755) != 0 && errno != EEXIST ? -1 : 0;
}

/* No shell: the URL and path are curl's argv as they are (--url, so a URL never reads as an option).
 * NULL on success, else why it failed. */
static const char *run_curl(const char *out, const char *url, char *why, size_t whylen)
{
    char *argv[] = { "curl", "-fsSL", "--max-time", "120", "-o", (char *)out,
                     "--url", (char *)url, NULL };
    pid_t pid;
    int rc, st;

    rc = posix_spawnp(&pid, "curl", NULL, NULL, argv, environ);
    if (rc != 0) {
        snprintf(why, whylen, "cannot run curl: %s", strerror(rc));
        return why;
    }
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) {
            snprintf(why, whylen, "waitpid: %s", strerror(errno));
            return why;
        }
    }
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0)
        return NULL;
    if (WIFEXITED(st))
        snprintf(why, whylen, "curl exit %d", WEXITSTATUS(st));
    else
        snprintf(why, whylen, "curl killed by signal %d", WTERMSIG(st));
    return why;
}

static int try_download(const char *dir, const char *file, const char *url,
                        int stale_minutes, int validate, const char *expected_blake2b)
{
    char path[512];
    char lockpath[576];
    char tmp[576];
    int force = 0;

    if (!url || !url[0] || !file || !file[0])
        return 0;

    snprintf(path, sizeof(path), "%s/%s", dir, file);
    if (access(path, R_OK) == 0 && expected_blake2b && expected_blake2b[0]
        && !blake2b_matches(path, expected_blake2b)) {
        LOG_INFO("aliases: '%s' blake2b mismatch vs checksum; will re-download\n",
                 file);
        force = 1;
    }
    if (!force && !file_stale(path, stale_minutes)) {
        int left = minutes_until_stale(path, stale_minutes);

        LOG_INFO("aliases: '%s' newer than stale_minutes (%d); skip download "
                 "(next forced download in ~%d min)\n",
                 file, stale_minutes, left > 0 ? left : stale_minutes);
        return 0;
    }

    /* The download lock lives in dir. */
    if (mkdir_p(dir) != 0) {
        LOG_WARNING("aliases: cannot create data_dir '%s': %s\n", dir, strerror(errno));
        return -1;
    }
    download_lock_path(lockpath, sizeof(lockpath), dir, file);
    for (;;) {
        int got = try_acquire_download_lock(lockpath);

        if (got == 1)
            break;
        if (got < 0)
            return -1;
        if (wait_for_peer_download(lockpath, path, file) == 0) {
            if (expected_blake2b && expected_blake2b[0]
                && access(path, R_OK) == 0
                && !blake2b_matches(path, expected_blake2b)) {
                LOG_WARNING("aliases: peer finished '%s' but blake2b still mismatches\n",
                            file);
                return -1;
            }
            return access(path, R_OK) == 0 ? 1 : 0;
        }
        /*
         * Peer failed / idle / timed out. Back off with jitter so several
         * waiters do not unlink+download in lockstep; O_EXCL still elects one.
         */
        sleep_download_retry_backoff(file);
        if (access(path, R_OK) == 0) {
            LOG_INFO("aliases: '%s' appeared during backoff; using peer result\n",
                     file);
            if (expected_blake2b && expected_blake2b[0]
                && !blake2b_matches(path, expected_blake2b)) {
                LOG_WARNING("aliases: '%s' present but blake2b still mismatches\n",
                            file);
                return -1;
            }
            return 1;
        }
        if (access(lockpath, F_OK) == 0) {
            LOG_WARNING("aliases: taking over download of '%s' "
                        "(removing peer lock after backoff)\n",
                        file);
            unlink(lockpath);
        }
    }

    snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)getpid());
    {
        int attempt;

        for (attempt = 1; attempt <= ALIAS_DOWNLOAD_ATTEMPTS; attempt++) {
            char failbuf[96];
            const char *fail = NULL;

            if (!still_own_download_lock(lockpath)) {
                LOG_WARNING("aliases: lost download lock for '%s' "
                            "(another instance took over); aborting\n",
                            file);
                unlink(tmp);
                return -1;
            }
            touch_download_lock(lockpath);

            LOG_INFO("aliases: downloading '%s' (attempt %d/%d)...\n",
                     file, attempt, ALIAS_DOWNLOAD_ATTEMPTS);
            fail = run_curl(tmp, url, failbuf, sizeof(failbuf));
            if (!fail) {
                if (validate == 1 && !json_download_valid(tmp, 0)) {
                    fail = "corrupt JSON";
                } else if (validate == 2 && !json_download_valid(tmp, 1)) {
                    fail = "corrupt subscriber JSON";
                } else if (expected_blake2b && expected_blake2b[0]
                           && !blake2b_matches(tmp, expected_blake2b)) {
                    fail = "blake2b checksum mismatch";
                } else if (rename(tmp, path) != 0) {
                    snprintf(failbuf, sizeof(failbuf), "rename failed: %s",
                             strerror(errno));
                    fail = failbuf;
                } else {
                    LOG_INFO("aliases: download of '%s' completed and saved to disk "
                             "(attempt %d/%d)\n",
                             file, attempt, ALIAS_DOWNLOAD_ATTEMPTS);
                    release_download_lock(lockpath);
                    return 1;
                }
            }

            unlink(tmp);
            if (!fail)
                fail = "unknown error";
            if (attempt >= ALIAS_DOWNLOAD_ATTEMPTS) {
                LOG_WARNING("aliases: download of '%s' failed after %d attempts (%s); "
                            "keeping previous file\n",
                            file, ALIAS_DOWNLOAD_ATTEMPTS, fail);
                break;
            }
            LOG_WARNING("aliases: download of '%s' attempt %d/%d failed (%s); "
                        "will retry after backoff\n",
                        file, attempt, ALIAS_DOWNLOAD_ATTEMPTS, fail);
            sleep_download_retry_backoff(file);
            /* Another instance may have finished while we backed off. */
            if (access(path, R_OK) == 0
                && !(expected_blake2b && expected_blake2b[0]
                     && !blake2b_matches(path, expected_blake2b))) {
                LOG_INFO("aliases: '%s' available after failed attempt; "
                         "using on-disk file\n",
                         file);
                if (still_own_download_lock(lockpath))
                    release_download_lock(lockpath);
                return 1;
            }
        }
    }
    if (still_own_download_lock(lockpath))
        release_download_lock(lockpath);
    return -1;
}

static char *read_file(const char *path, size_t *out_len)
{
    FILE *fp;
    char *buf;
    long n;

    fp = fopen(path, "rb");
    if (!fp)
        return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    n = ftell(fp);
    if (n < 0) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    buf = (char *)malloc((size_t)n + 1U);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    if (fread(buf, 1, (size_t)n, fp) != (size_t)n) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    buf[n] = '\0';
    fclose(fp);
    if (out_len)
        *out_len = (size_t)n;
    return buf;
}

static void normalize_callsign_key(const char *src, char *dst, size_t dstlen)
{
    size_t i = 0;

    while (*src && isspace((unsigned char)*src))
        src++;
    while (*src && i + 1 < dstlen) {
        if (*src == '-' || *src == '/')
            break;
        dst[i++] = (char)toupper((unsigned char)*src++);
    }
    while (i > 0 && isspace((unsigned char)dst[i - 1]))
        i--;
    dst[i] = '\0';
}

static size_t next_pow2(size_t n)
{
    size_t c = ALIAS_MIN_CAP;

    if (n < ALIAS_MIN_CAP)
        return ALIAS_MIN_CAP;
    while (c < n)
        c <<= 1;
    return c;
}

/* Rehash into new power-of-two capacity. Returns 0 on success. */
static int alias_rehash(adn_bridge_aliases_t *a, size_t new_cap)
{
    alias_id_slot_t *nid;
    alias_cs_slot_t *ncs;
    size_t i, mask;

    if (new_cap < ALIAS_MIN_CAP || (new_cap & (new_cap - 1)) != 0)
        return -1;

    nid = (alias_id_slot_t *)calloc(new_cap, sizeof(*nid));
    ncs = (alias_cs_slot_t *)calloc(new_cap, sizeof(*ncs));
    if (!nid || !ncs) {
        free(nid);
        free(ncs);
        return -1;
    }

    mask = new_cap - 1;
    if (a->id_tab) {
        for (i = 0; i < a->cap; i++) {
            int id = a->id_tab[i].id;
            unsigned h;

            if (id == 0)
                continue;
            h = hash_id(id) & (unsigned)mask;
            while (nid[h].id != 0)
                h = (h + 1) & (unsigned)mask;
            nid[h] = a->id_tab[i];
        }
    }
    if (a->cs_tab) {
        for (i = 0; i < a->cap; i++) {
            unsigned h;

            if (!a->cs_tab[i].callsign[0])
                continue;
            h = hash_str(a->cs_tab[i].callsign) & (unsigned)mask;
            while (ncs[h].callsign[0])
                h = (h + 1) & (unsigned)mask;
            ncs[h] = a->cs_tab[i];
        }
    }

    free(a->id_tab);
    free(a->cs_tab);
    a->id_tab = nid;
    a->cs_tab = ncs;
    a->cap = new_cap;
    return 0;
}

static int alias_ensure_cap(adn_bridge_aliases_t *a)
{
    size_t need;

    if (a->cap == 0)
        return alias_rehash(a, ALIAS_MIN_CAP);

    need = a->count + 1;
    if (need * ALIAS_LOAD_DEN < a->cap * ALIAS_LOAD_NUM)
        return 0;
    return alias_rehash(a, next_pow2(a->cap + 1));
}

static int alias_put_id(adn_bridge_aliases_t *a, int id, const char *key)
{
    unsigned h, mask;

    if (alias_ensure_cap(a) != 0)
        return 0;
    mask = (unsigned)(a->cap - 1);
    h = hash_id(id) & mask;
    for (;;) {
        if (a->id_tab[h].id == 0) {
            a->id_tab[h].id = id;
            strncpy(a->id_tab[h].callsign, key, 10);
            a->id_tab[h].callsign[10] = '\0';
            a->count++;
            return 1;
        }
        if (a->id_tab[h].id == id) {
            strncpy(a->id_tab[h].callsign, key, 10);
            a->id_tab[h].callsign[10] = '\0';
            return 0;
        }
        h = (h + 1) & mask;
    }
}

static void alias_put_cs(adn_bridge_aliases_t *a, int id, const char *key, int prefer)
{
    unsigned h, mask;

    if (!a->cs_tab || a->cap == 0)
        return;
    mask = (unsigned)(a->cap - 1);
    h = hash_str(key) & mask;
    for (;;) {
        if (!a->cs_tab[h].callsign[0]) {
            strncpy(a->cs_tab[h].callsign, key, 10);
            a->cs_tab[h].callsign[10] = '\0';
            a->cs_tab[h].id = id;
            return;
        }
        if (strcmp(a->cs_tab[h].callsign, key) == 0) {
            if (prefer)
                a->cs_tab[h].id = id;
            return;
        }
        h = (h + 1) & mask;
    }
}

static void insert_alias(adn_bridge_aliases_t *a, int id, const char *callsign)
{
    char key[16];

    if (id <= 0 || !callsign || !callsign[0])
        return;
    normalize_callsign_key(callsign, key, sizeof(key));
    if (!key[0])
        return;

    alias_put_id(a, id, key);
    alias_put_cs(a, id, key, 0);
}

static void upsert_alias(adn_bridge_aliases_t *a, int id, const char *callsign)
{
    char key[16];

    if (id <= 0 || !callsign || !callsign[0])
        return;
    normalize_callsign_key(callsign, key, sizeof(key));
    if (!key[0])
        return;

    alias_put_id(a, id, key);
    alias_put_cs(a, id, key, 1);
}

static int parse_subscriber_json(adn_bridge_aliases_t *a, const char *path, int local_override)
{
    char *data;
    size_t len;
    yyjson_doc *doc;
    yyjson_read_err err;
    yyjson_val *root, *results;
    size_t idx, max;
    yyjson_val *item;
    int loaded = 0;

    data = read_file(path, &len);
    if (!data) {
        LOG_WARNING("aliases: cannot read %s: %s (ignored)\n", path, strerror(errno));
        return -1;
    }

    doc = yyjson_read_opts(data, len, 0, NULL, &err);
    if (!doc) {
        LOG_WARNING("aliases: ignoring corrupt file %s (JSON parse error at pos %zu: %s)\n",
                    path, (size_t)err.pos, err.msg);
        free(data);
        return -1;
    }

    root = yyjson_doc_get_root(doc);
    results = yyjson_obj_get(root, "results");
    if (!results || !yyjson_is_arr(results)) {
        LOG_WARNING("aliases: ignoring corrupt file %s (missing results array)\n", path);
        yyjson_doc_free(doc);
        free(data);
        return -1;
    }

    yyjson_arr_foreach(results, idx, max, item) {
        yyjson_val *idv = yyjson_obj_get(item, "id");
        yyjson_val *csv = yyjson_obj_get(item, "callsign");
        int id;

        if (!idv || !csv || !yyjson_is_str(csv))
            continue;
        if (yyjson_is_uint(idv))
            id = (int)yyjson_get_uint(idv);
        else if (yyjson_is_sint(idv))
            id = (int)yyjson_get_sint(idv);
        else
            continue;

        if (local_override)
            upsert_alias(a, id, yyjson_get_str(csv));
        else
            insert_alias(a, id, yyjson_get_str(csv));
        loaded++;
    }

    yyjson_doc_free(doc);
    free(data);
    LOG_INFO("aliases: loaded %d records from %s\n", loaded, path);
    return loaded > 0 ? 0 : -1;
}

static int load_file(adn_bridge_aliases_t *a, const char *dir, const char *file,
                     int local_override, const char *expected_blake2b)
{
    char path[512];
    int rc;

    if (!file || !file[0])
        return 0;
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    if (access(path, R_OK) != 0)
        return 0;
    /* Always verify blake2b when a checksum is present (adn-server parity). */
    if (!local_override && expected_blake2b && expected_blake2b[0]
        && !blake2b_matches(path, expected_blake2b)) {
        LOG_WARNING("aliases: ignoring %s (blake2b checksum mismatch / corrupt or incomplete)\n",
                    path);
        return -1;
    }
    /* parse_subscriber_json validates JSON shape (results[]). */
    rc = parse_subscriber_json(a, path, local_override);
    if (rc < 0 && local_override) {
        LOG_WARNING("aliases: ignoring local overlay %s (corrupt JSON)\n", path);
        return 0;
    }
    return rc;
}

/* Returns 1 if subscriber_ids was freshly downloaded, 0 otherwise.
 * force_subscriber: treat subscriber as stale (e.g. missing file on reload). */
static int aliases_download(const adn_bridge_aliases_cfg_t *cfg, int force_subscriber)
{
    char csum_path[512];
    char expect[BLAKE2B_HEX_LEN + 1];
    int sub_stale;
    int fetched = 0;

    /* Checksum is optional: download if configured; missing → JSON-only accept. */
    if (cfg->checksum_file[0] && cfg->checksum_url[0]) {
        if (try_download(cfg->data_dir, cfg->checksum_file, cfg->checksum_url,
                         force_subscriber ? 0 : cfg->stale_minutes, 1, NULL) < 0) {
            snprintf(csum_path, sizeof(csum_path), "%s/%s",
                     cfg->data_dir, cfg->checksum_file);
            if (access(csum_path, R_OK) != 0)
                LOG_INFO("aliases: no checksum file; accepting subscriber JSON if valid\n");
        }
    }

    load_subscriber_checksum(cfg, expect);
    if (expect[0])
        LOG_DEBUG("aliases: verifying subscriber_ids with blake2b from checksum file\n");
    else if (cfg->checksum_file[0])
        LOG_INFO("aliases: checksum file has no '%s' entry; accepting valid JSON\n",
                 ALIAS_CHECKSUM_KEY_SUBSCRIBER);

    sub_stale = force_subscriber ? 0 : cfg->stale_minutes;
    if (cfg->subscriber_file[0] && cfg->subscriber_url[0]) {
        if (try_download(cfg->data_dir, cfg->subscriber_file, cfg->subscriber_url,
                         sub_stale, 2, expect[0] ? expect : NULL) > 0)
            fetched = 1;
    }
    return fetched;
}

static int aliases_build(const adn_bridge_aliases_cfg_t *cfg, adn_bridge_aliases_t **out)
{
    adn_bridge_aliases_t *a;
    char expect[BLAKE2B_HEX_LEN + 1];
    char path[512];
    int sub_rc;

    a = (adn_bridge_aliases_t *)calloc(1, sizeof(*a));
    if (!a)
        return -1;

    load_subscriber_checksum(cfg, expect);
    if (expect[0])
        LOG_DEBUG("aliases: requiring blake2b match for subscriber_ids\n");

    /* Main DB: if the file exists it must pass JSON + checksum (when present). */
    if (cfg->subscriber_file[0]) {
        snprintf(path, sizeof(path), "%s/%s", cfg->data_dir, cfg->subscriber_file);
        if (access(path, R_OK) == 0) {
            sub_rc = load_file(a, cfg->data_dir, cfg->subscriber_file, 0,
                               expect[0] ? expect : NULL);
            if (sub_rc < 0) {
                LOG_WARNING("aliases: subscriber file ignored (corrupt or checksum failed); "
                            "aborting in-memory rebuild\n");
                adn_bridge_aliases_free(a);
                return -1;
            }
        }
    }

    /* Local overlay is optional; invalid local is skipped, not fatal. */
    load_file(a, cfg->data_dir, cfg->local_subscriber_file, 1, NULL);
    aliases_record_mtimes(a, cfg);

    if (a->count == 0) {
        LOG_WARNING("aliases: no subscriber records loaded (YSF talker lookup disabled)\n");
    } else {
        LOG_INFO("aliases: in-memory table ready (%zu subscriber IDs, open-addr cap=%zu, ~%.1f MiB)\n",
                 a->count, a->cap,
                 (a->cap * (sizeof(alias_id_slot_t) + sizeof(alias_cs_slot_t)))
                     / (1024.0 * 1024.0));
    }

    *out = a;
    return 0;
}

int adn_bridge_aliases_load(const adn_bridge_aliases_cfg_t *cfg, adn_bridge_aliases_t **out)
{
    int fetched;
    char path[512];
    time_t mt;

    if (!cfg || !out)
        return -1;

    fetched = aliases_download(cfg, 0);
    if (aliases_build(cfg, out) != 0)
        return -1;
    if (fetched) {
        (*out)->stamp.last_fetch_time = time(NULL);
        if (cfg->stale_minutes > 0)
            LOG_INFO("aliases: stale timer reset after download "
                     "(next re-download in %d min)\n",
                     cfg->stale_minutes);
    } else if (cfg->stale_minutes > 0 && cfg->subscriber_file[0]) {
        /* Align wall timer to on-disk mtime so skip-at-startup keeps the
         * remaining stale_minutes window (not a fresh full countdown). */
        snprintf(path, sizeof(path), "%s/%s", cfg->data_dir, cfg->subscriber_file);
        mt = file_mtime(path);
        if (mt > 0 && !file_stale(path, cfg->stale_minutes)) {
            int left = minutes_until_stale(path, cfg->stale_minutes);

            (*out)->stamp.last_fetch_time = mt;
            LOG_INFO("aliases: using existing '%s'; stale timer from file mtime "
                     "(next forced download in ~%d min)\n",
                     cfg->subscriber_file, left > 0 ? left : cfg->stale_minutes);
        }
    }
    return 0;
}

static int aliases_needs_download(const adn_bridge_aliases_cfg_t *cfg,
                                  const alias_stamp_t *st)
{
    char path[512];
    char expect[BLAKE2B_HEX_LEN + 1];
    time_t now;

    if (cfg->stale_minutes <= 0)
        return 0;
    if (!cfg->subscriber_file[0] || !cfg->subscriber_url[0])
        return 0;

    /* A successful download (e.g. forced from reload_minutes) restarts stale. */
    now = time(NULL);
    if (st->last_fetch_time > 0
        && (now - st->last_fetch_time) < (time_t)cfg->stale_minutes * 60)
        return 0;

    snprintf(path, sizeof(path), "%s/%s", cfg->data_dir, cfg->subscriber_file);
    if (file_stale(path, cfg->stale_minutes))
        return 1;
    load_subscriber_checksum(cfg, expect);
    if (expect[0] && access(path, R_OK) == 0 && !blake2b_matches(path, expect))
        return 1;
    return 0;
}

/* One maintenance pass on the refresher thread: re-download when stale/checksum
 * mismatch, and/or rebuild when on-disk mtime is newer (reload_minutes).
 * Returns the rebuilt table, or NULL when unchanged or on failure. */
static adn_bridge_aliases_t *alias_refresh_step(const adn_bridge_aliases_cfg_t *cfg,
                                                alias_stamp_t *st, size_t *count)
{
    adn_bridge_aliases_t *neu = NULL;
    size_t prev_count = *count;
    time_t now = time(NULL);
    int did_download = 0;
    int want_reload = 0;

    if (aliases_needs_download(cfg, st)) {
        LOG_INFO("aliases: subscriber data stale or checksum mismatch; starting download\n");
        if (aliases_download(cfg, 0) > 0)
            did_download = 1;
        want_reload = 1;
    }

    if (!want_reload && cfg->reload_minutes > 0) {
        if (now - st->last_mtime_check >= (time_t)cfg->reload_minutes * 60) {
            char newer[64];
            char path[512];

            st->last_mtime_check = now;
            snprintf(path, sizeof(path), "%s/%s", cfg->data_dir, cfg->subscriber_file);
            if (cfg->subscriber_file[0] && access(path, R_OK) != 0) {
                if (cfg->subscriber_url[0]) {
                    LOG_INFO("aliases: subscriber file missing ('%s'); forcing download\n",
                             cfg->subscriber_file);
                    if (aliases_download(cfg, 1) > 0)
                        did_download = 1;
                    want_reload = 1;
                } else {
                    LOG_WARNING("aliases: subscriber file missing ('%s') and "
                                "subscriber_url empty; keeping previous in-memory table\n",
                                cfg->subscriber_file);
                }
            } else if (aliases_disk_newer(cfg, st, newer, sizeof(newer))) {
                LOG_INFO("aliases: newer on-disk file detected ('%s'); "
                         "attempting in-memory reload\n",
                         newer[0] ? newer : "?");
                want_reload = 1;
            }
        }
    }

    if (!want_reload)
        return NULL;

    LOG_INFO("aliases: rebuilding in-memory table from disk "
             "(previous entries=%zu)%s\n",
             prev_count, did_download ? " after download" : "");
    /* aliases_build always re-checks blake2b (if present) and JSON validity. */
    if (aliases_build(cfg, &neu) != 0) {
        LOG_WARNING("aliases: in-memory table NOT updated "
                    "(file ignored: corrupt JSON or checksum mismatch); "
                    "keeping previous table (%zu entries)\n",
                    prev_count);
        return NULL;
    }
    if (neu->count == 0 && prev_count > 0) {
        LOG_WARNING("aliases: in-memory table NOT updated "
                    "(rebuild produced 0 entries); keeping previous table (%zu entries)\n",
                    prev_count);
        adn_bridge_aliases_free(neu);
        return NULL;
    }

    /* Keep or reset stale countdown across the hot-swap. */
    if (did_download) {
        neu->stamp.last_fetch_time = time(NULL);
        if (cfg->stale_minutes > 0)
            LOG_INFO("aliases: stale timer reset after download "
                     "(next re-download in %d min)\n",
                     cfg->stale_minutes);
    } else {
        neu->stamp.last_fetch_time = st->last_fetch_time;
    }
    *st = neu->stamp;
    *count = neu->count;
    LOG_INFO("aliases: in-memory table UPDATED (%zu -> %zu entries)%s\n",
             prev_count, neu->count,
             did_download ? " after download" : " from newer on-disk file");
    return neu;
}

/* A curl download can take minutes; shutdown does not wait for it. */
#define ALIAS_REFRESHER_STOP_WAIT_SEC 2

struct adn_bridge_alias_refresher {
    adn_bridge_aliases_cfg_t cfg;
    /* Owned by the refresher thread: the main thread's tables are never touched there. */
    alias_stamp_t stamp;
    size_t count;
    unsigned interval_ms;
    _Atomic(adn_bridge_aliases_t *) fresh;   /* refresher -> main */
    _Atomic(adn_bridge_aliases_t *) retired; /* main -> refresher, to free */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int stop;
    pthread_t thread;
};

static int refresher_wait(adn_bridge_alias_refresher_t *r)
{
    struct timespec until;
    int stop;

    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_sec += r->interval_ms / 1000U;
    until.tv_nsec += (long)(r->interval_ms % 1000U) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&r->mu);
    while (!r->stop && pthread_cond_timedwait(&r->cv, &r->mu, &until) != ETIMEDOUT)
        ;
    stop = r->stop;
    pthread_mutex_unlock(&r->mu);
    return stop;
}

static void *refresher_main(void *arg)
{
    adn_bridge_alias_refresher_t *r = arg;

    while (!refresher_wait(r)) {
        adn_bridge_aliases_t *neu;

        adn_bridge_aliases_free(atomic_exchange(&r->retired, NULL));
        neu = alias_refresh_step(&r->cfg, &r->stamp, &r->count);
        if (neu) /* a table still unclaimed was never seen by the main thread */
            adn_bridge_aliases_free(atomic_exchange(&r->fresh, neu));
    }
    return NULL;
}

static void refresher_free(adn_bridge_alias_refresher_t *r)
{
    adn_bridge_aliases_free(atomic_load(&r->fresh));
    adn_bridge_aliases_free(atomic_load(&r->retired));
    pthread_cond_destroy(&r->cv);
    pthread_mutex_destroy(&r->mu);
    free(r);
}

adn_bridge_alias_refresher_t *adn_bridge_alias_refresher_start(const adn_bridge_aliases_cfg_t *cfg,
                                                               const adn_bridge_aliases_t *current,
                                                               unsigned interval_ms)
{
    adn_bridge_alias_refresher_t *r;
    pthread_condattr_t ca;

    if (!cfg || !current)
        return NULL;
    r = (adn_bridge_alias_refresher_t *)calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->cfg = *cfg;
    r->stamp = current->stamp;
    r->count = current->count;
    r->interval_ms = interval_ms;
    atomic_init(&r->fresh, NULL);
    atomic_init(&r->retired, NULL);
    pthread_mutex_init(&r->mu, NULL);
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&r->cv, &ca);
    pthread_condattr_destroy(&ca);
    if (pthread_create(&r->thread, NULL, refresher_main, r) != 0) {
        LOG_WARNING("aliases: cannot start refresh thread; aliases stay as loaded\n");
        refresher_free(r);
        return NULL;
    }
    return r;
}

int adn_bridge_alias_refresher_swap(adn_bridge_alias_refresher_t *r, adn_bridge_aliases_t **aliases)
{
    adn_bridge_aliases_t *neu;

    if (!r || !atomic_load_explicit(&r->fresh, memory_order_relaxed))
        return 0;
    neu = atomic_exchange(&r->fresh, NULL);
    /* Non-NULL only if the refresher has not yet freed the table retired by the last swap. */
    adn_bridge_aliases_free(atomic_exchange(&r->retired, *aliases));
    *aliases = neu;
    return 1;
}

void adn_bridge_alias_refresher_stop(adn_bridge_alias_refresher_t *r)
{
    struct timespec until;

    if (!r)
        return;
    pthread_mutex_lock(&r->mu);
    r->stop = 1;
    pthread_cond_signal(&r->cv);
    pthread_mutex_unlock(&r->mu);
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ALIAS_REFRESHER_STOP_WAIT_SEC;
    if (pthread_timedjoin_np(r->thread, NULL, &until) != 0) {
        /* The thread still uses r until the process exits. */
        LOG_WARNING("aliases: refresh still downloading at shutdown; not waiting for it\n");
        return;
    }
    refresher_free(r);
}

void adn_bridge_aliases_free(adn_bridge_aliases_t *a)
{
    if (!a)
        return;
    free(a->id_tab);
    free(a->cs_tab);
    free(a);
}

int adn_bridge_alias_lookup_id(const adn_bridge_aliases_t *aliases, const char *callsign)
{
    char key[16];
    unsigned h, mask;
    size_t probes;

    if (!aliases || !aliases->cs_tab || aliases->cap == 0 || !callsign || !callsign[0])
        return 0;
    normalize_callsign_key(callsign, key, sizeof(key));
    if (!key[0])
        return 0;
    mask = (unsigned)(aliases->cap - 1);
    h = hash_str(key) & mask;
    for (probes = 0; probes < aliases->cap; probes++) {
        if (!aliases->cs_tab[h].callsign[0])
            return 0;
        if (strcmp(aliases->cs_tab[h].callsign, key) == 0)
            return aliases->cs_tab[h].id;
        h = (h + 1) & mask;
    }
    return 0;
}

int adn_bridge_alias_lookup_callsign(const adn_bridge_aliases_t *aliases, int dmrid, char out[10])
{
    unsigned h, mask;
    size_t probes;
    int i;

    if (!aliases || !aliases->id_tab || aliases->cap == 0 || dmrid <= 0 || !out)
        return 0;
    memset(out, ' ', 10);
    mask = (unsigned)(aliases->cap - 1);
    h = hash_id(dmrid) & mask;
    for (probes = 0; probes < aliases->cap; probes++) {
        if (aliases->id_tab[h].id == 0)
            return 0;
        if (aliases->id_tab[h].id == dmrid) {
            for (i = 0; i < 10 && aliases->id_tab[h].callsign[i]; i++)
                out[i] = (char)toupper((unsigned char)aliases->id_tab[h].callsign[i]);
            return 1;
        }
        h = (h + 1) & mask;
    }
    return 0;
}
