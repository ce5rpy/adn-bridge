/*
 * Alias refresher: the rebuild runs off the caller's thread.
 *
 * Copyright (C) 2026  Rodrigo Pérez, CE5RPY <ce5rpy@qmd.cl>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Included, not linked: the test rewinds the stamp the refresher starts from. */
#include "../aliases.c"

#include <assert.h>

#define BIG_RECORDS 300000

static int64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void write_subscribers(const char *path, int n, time_t mtime)
{
    FILE *fp = fopen(path, "w");
    struct utimbuf ut = { mtime, mtime };
    int i;

    assert(fp);
    fputs("{\"results\":[", fp);
    for (i = 0; i < n; i++)
        fprintf(fp, "%s{\"id\":%d,\"callsign\":\"T%06d\"}", i ? "," : "", 7000000 + i, i);
    fputs("]}", fp);
    fclose(fp);
    assert(utime(path, &ut) == 0);
}

/* One-record table loaded from a fresh dir, reloaded from disk only (no download). */
static adn_bridge_aliases_t *load_one(char dir[], char *path, size_t pathlen,
                                      adn_bridge_aliases_cfg_t *cfg)
{
    adn_bridge_aliases_t *a = NULL;

    assert(mkdtemp(dir));
    snprintf(path, pathlen, "%s/subscriber_ids.json", dir);
    adn_bridge_aliases_cfg_init(cfg);
    snprintf(cfg->data_dir, sizeof(cfg->data_dir), "%s", dir);
    snprintf(cfg->subscriber_file, sizeof(cfg->subscriber_file), "subscriber_ids.json");
    cfg->subscriber_url[0] = cfg->local_subscriber_file[0] = '\0';
    cfg->checksum_file[0] = cfg->checksum_url[0] = '\0';
    cfg->stale_minutes = 0;
    cfg->reload_minutes = 1;
    write_subscribers(path, 1, time(NULL) - 60);
    assert(adn_bridge_aliases_load(cfg, &a) == 0 && a->count == 1);
    return a;
}

static void test_rebuild_never_blocks_the_swapping_thread(void)
{
    char dir[] = "/tmp/adn-test-aliases-XXXXXX";
    char path[600];
    char cs[10];
    adn_bridge_aliases_cfg_t cfg;
    adn_bridge_aliases_t *cur = load_one(dir, path, sizeof(path), &cfg), *sync_built = NULL;
    adn_bridge_alias_refresher_t *r;
    int64_t t0, start, sync_ns, worst_swap_ns = 0, stop_ns;
    int swapped = 0;

    write_subscribers(path, BIG_RECORDS, time(NULL));
    t0 = now_ns();
    assert(aliases_build(&cfg, &sync_built) == 0 && sync_built->count == BIG_RECORDS);
    sync_ns = now_ns() - t0;
    adn_bridge_aliases_free(sync_built);

    cur->stamp.last_mtime_check = 0;
    r = adn_bridge_alias_refresher_start(&cfg, cur, 1);
    assert(r);
    start = now_ns();
    while (!swapped && now_ns() - start < 10000000000LL) {
        int64_t d;

        t0 = now_ns();
        swapped = adn_bridge_alias_refresher_swap(r, &cur);
        d = now_ns() - t0;
        if (d > worst_swap_ns)
            worst_swap_ns = d;
        if (!swapped)
            usleep(200);
    }
    t0 = now_ns();
    adn_bridge_alias_refresher_stop(r);
    stop_ns = now_ns() - t0;

    printf("aliases: synchronous rebuild %.1f ms, worst swap %.3f ms, stop %.1f ms\n",
           sync_ns / 1e6, worst_swap_ns / 1e6, stop_ns / 1e6);
    assert(swapped);
    assert(cur->count == BIG_RECORDS);
    assert(adn_bridge_alias_lookup_callsign(cur, 7000000 + BIG_RECORDS - 1, cs)
           && memcmp(cs, "T299999   ", 10) == 0);
    /* The rebuild the refresher took over is the one that would otherwise stall the voice loop. */
    assert(sync_ns > 20 * 1000000LL);
    assert(worst_swap_ns < 1000000LL);
    assert(stop_ns < 500000000LL);

    adn_bridge_aliases_free(cur);
    unlink(path);
    rmdir(dir);
}

static void test_stop_wakes_a_waiting_refresher(void)
{
    char dir[] = "/tmp/adn-test-aliases-XXXXXX";
    char path[600];
    adn_bridge_aliases_cfg_t cfg;
    adn_bridge_aliases_t *cur = load_one(dir, path, sizeof(path), &cfg);
    adn_bridge_alias_refresher_t *r = adn_bridge_alias_refresher_start(&cfg, cur, 60000);
    int64_t t0;

    assert(r);
    usleep(20000);
    t0 = now_ns();
    adn_bridge_alias_refresher_stop(r);
    assert(now_ns() - t0 < 500000000LL);

    adn_bridge_aliases_free(cur);
    unlink(path);
    rmdir(dir);
}

/* The URL and paths reach curl as they are: no shell to quote for, and data_dir created like mkdir -p. */
static void test_download_takes_url_and_dir_verbatim(void)
{
    char root[] = "/tmp/adn-test-aliases-XXXXXX";
    char src[128], url[160], dir[128], got[192];
    adn_bridge_aliases_t *a = NULL;
    adn_bridge_aliases_cfg_t cfg;
    char cs[10];

    assert(mkdtemp(root));
    snprintf(src, sizeof(src), "%s/o'hara;$(id).json", root);
    snprintf(url, sizeof(url), "file://%s", src);
    snprintf(dir, sizeof(dir), "%s/var/lib/adn", root);
    write_subscribers(src, 3, time(NULL));

    assert(try_download(dir, "subscriber_ids.json", url, 0, 2, NULL) == 1);

    adn_bridge_aliases_cfg_init(&cfg);
    snprintf(cfg.data_dir, sizeof(cfg.data_dir), "%s", dir);
    snprintf(cfg.subscriber_file, sizeof(cfg.subscriber_file), "subscriber_ids.json");
    cfg.subscriber_url[0] = cfg.local_subscriber_file[0] = '\0';
    cfg.checksum_file[0] = cfg.checksum_url[0] = '\0';
    assert(adn_bridge_aliases_load(&cfg, &a) == 0 && a->count == 3);
    assert(adn_bridge_alias_lookup_callsign(a, 7000002, cs) && memcmp(cs, "T000002   ", 10) == 0);
    adn_bridge_aliases_free(a);

    snprintf(got, sizeof(got), "%s/subscriber_ids.json", dir);
    unlink(got);
    rmdir(dir);
    snprintf(got, sizeof(got), "%s/var/lib", root);
    rmdir(got);
    snprintf(got, sizeof(got), "%s/var", root);
    rmdir(got);
    unlink(src);
    rmdir(root);
}

int main(void)
{
    test_download_takes_url_and_dir_verbatim();
    test_rebuild_never_blocks_the_swapping_thread();
    test_stop_wakes_a_waiting_refresher();
    printf("test_aliases: ok\n");
    return 0;
}
