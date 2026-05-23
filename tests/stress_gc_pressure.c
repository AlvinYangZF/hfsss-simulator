/*
 * stress_gc_pressure.c — GC behavior under extreme capacity pressure.
 *
 * Fills the device to a configurable high-water mark (default 95%), then
 * runs sustained random overwrites while logging per-second GC metrics to
 * CSV. Captures GC degradation, WAF explosion, and latency spikes at the
 * edge condition where free blocks are scarce.
 *
 * Usage:
 *   ./stress_gc_pressure [duration_s] [fill_pct] [csv_path]
 *   Defaults: 600s, 95% fill, stress_gc_pressure.csv
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <signal.h>
#include "pcie/nvme_uspace.h"
#include "ftl/ftl.h"
#include "ftl/gc.h"
#include "ftl/block.h"
#include "common/common.h"

/* ---------------------------------------------------------------
 * Configuration
 * ------------------------------------------------------------- */
#define LBA_SIZE           4096
#define IOS_PER_BATCH      64
#define CSV_INTERVAL_SEC   1
#define LATENCY_WINDOW     1000
#define SEED               0xCAFEBABEu

/* ---------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------- */
static uint64_t now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec;
}

static const char *now_ts(void) {
    static char buf[16];
    time_t t = time(NULL);
    struct tm *tm_info = localtime(&t);
    strftime(buf, sizeof(buf), "%H:%M:%S", tm_info);
    return buf;
}

static uint32_t lcg(uint32_t state) {
    return state * 1664525u + 1013904223u;
}

static void fill_pattern(void *buf, uint32_t lba_idx, uint64_t gen) {
    uint32_t *p = (uint32_t *)buf;
    uint32_t s = (uint32_t)(lba_idx ^ (gen * 0x9e3779b9u));
    for (int i = 0; i < (int)(LBA_SIZE / 4); i++) {
        s = lcg(s);
        p[i] = s;
    }
}

static bool verify_pattern(const void *buf, uint32_t lba_idx, uint64_t gen) {
    const uint32_t *p = (const uint32_t *)buf;
    uint32_t s = (uint32_t)(lba_idx ^ (gen * 0x9e3779b9u));
    for (int i = 0; i < (int)(LBA_SIZE / 4); i++) {
        s = lcg(s);
        if (p[i] != s) return false;
    }
    return true;
}

static volatile bool g_stop = false;
static void handle_sigint(int sig) { (void)sig; g_stop = true; }

/* ---------------------------------------------------------------
 * Rolling latency tracker (simple ring buffer for P99)
 * ------------------------------------------------------------- */
struct latency_ring {
    uint64_t buf[LATENCY_WINDOW];
    uint32_t head;
    uint32_t count;
};

static void lat_init(struct latency_ring *r) {
    memset(r, 0, sizeof(*r));
}

static void lat_record(struct latency_ring *r, uint64_t ns) {
    r->buf[r->head] = ns;
    r->head = (r->head + 1) % LATENCY_WINDOW;
    if (r->count < LATENCY_WINDOW) r->count++;
}

static uint64_t lat_p99(struct latency_ring *r) {
    if (r->count == 0) return 0;
    /* Copy and sort for percentile (partial sort to P99) */
    uint64_t copy[LATENCY_WINDOW];
    memcpy(copy, r->buf, r->count * sizeof(uint64_t));
    /* Simple insertion sort for small ring; adequate for 1K entries */
    for (uint32_t i = 1; i < r->count; i++) {
        uint64_t v = copy[i];
        int32_t j = (int32_t)i - 1;
        while (j >= 0 && copy[j] > v) {
            copy[j + 1] = copy[j];
            j--;
        }
        copy[j + 1] = v;
    }
    uint32_t idx = (uint32_t)(r->count * 0.99);
    if (idx >= r->count) idx = r->count - 1;
    return copy[idx];
}

/* ---------------------------------------------------------------
 * main
 * ------------------------------------------------------------- */
int main(int argc, char *argv[]) {
    signal(SIGINT, handle_sigint);

    int    duration_s = 600;
    int    fill_pct   = 95;
    const char *csv_path = "stress_gc_pressure.csv";

    if (argc >= 2) duration_s = atoi(argv[1]);
    if (argc >= 3) fill_pct   = atoi(argv[2]);
    if (argc >= 4) csv_path   = argv[3];

    if (duration_s < 10)  duration_s = 10;
    if (fill_pct < 10)    fill_pct   = 10;
    if (fill_pct > 98)    fill_pct   = 98;

    printf("========================================\n");
    printf("HFSSS GC Pressure Stress Test\n");
    printf("========================================\n");
    printf("Started    : %s\n", now_ts());
    printf("Duration   : %d seconds\n", duration_s);
    printf("Fill %%     : %d%%\n", fill_pct);
    printf("CSV output : %s\n", csv_path);
    uint64_t total_errors = 1;

    printf("----------------------------------------\n\n");

    /* ---- device init ---- */
    struct nvme_uspace_config cfg;
    nvme_uspace_config_default(&cfg);
    cfg.sssim_cfg.channel_count      = 2;
    cfg.sssim_cfg.chips_per_channel  = 1;
    cfg.sssim_cfg.dies_per_chip      = 1;
    cfg.sssim_cfg.planes_per_die     = 1;
    cfg.sssim_cfg.blocks_per_plane   = 128;
    cfg.sssim_cfg.pages_per_block    = 256;
    cfg.sssim_cfg.page_size          = 4096;
    uint64_t raw_pages = (uint64_t)cfg.sssim_cfg.channel_count
                       * cfg.sssim_cfg.chips_per_channel
                       * cfg.sssim_cfg.dies_per_chip
                       * cfg.sssim_cfg.planes_per_die
                       * cfg.sssim_cfg.blocks_per_plane
                       * cfg.sssim_cfg.pages_per_block;
    cfg.sssim_cfg.total_lbas = raw_pages * (100 - cfg.sssim_cfg.op_ratio) / 100;

    struct nvme_uspace_dev dev;
    if (nvme_uspace_dev_init(&dev, &cfg) != HFSSS_OK) {
        fprintf(stderr, "[FATAL] nvme_uspace_dev_init failed\n");
        return 1;
    }
    if (nvme_uspace_dev_start(&dev) != HFSSS_OK) {
        fprintf(stderr, "[FATAL] nvme_uspace_dev_start failed\n");
        nvme_uspace_dev_cleanup(&dev);
        return 1;
    }
    if (nvme_uspace_create_io_cq(&dev, 1, 256, false) != HFSSS_OK ||
        nvme_uspace_create_io_sq(&dev, 1, 256, 1, 0)  != HFSSS_OK) {
        fprintf(stderr, "[FATAL] queue creation failed\n");
        nvme_uspace_dev_stop(&dev);
        nvme_uspace_dev_cleanup(&dev);
        return 1;
    }

    struct nvme_identify_ns ns_id;
    nvme_uspace_identify_ns(&dev, 1, &ns_id);
    uint64_t total_lbas = ns_id.nsze > 0 ? ns_id.nsze : 1024;
    uint64_t fill_lbas  = total_lbas * (uint64_t)fill_pct / 100;

    printf("[INFO] Device capacity: %llu LBAs (%llu MB)\n",
           (unsigned long long)total_lbas,
           (unsigned long long)(total_lbas * LBA_SIZE / (1024*1024)));
    printf("[INFO] Fill target: %llu LBAs (%llu%% = %llu MB)\n",
           (unsigned long long)fill_lbas, (unsigned long long)fill_pct,
           (unsigned long long)(fill_lbas * LBA_SIZE / (1024*1024)));

    /* ---- tracking arrays ---- */
    uint64_t *lba_gen = calloc(total_lbas, sizeof(uint64_t));
    uint8_t  *wbuf    = malloc(LBA_SIZE);
    uint8_t  *rbuf    = malloc(LBA_SIZE);
    struct latency_ring write_lat, read_lat;
    lat_init(&write_lat);
    lat_init(&read_lat);

    if (!lba_gen || !wbuf || !rbuf) {
        fprintf(stderr, "[FATAL] OOM allocating buffers\n");
        goto cleanup;
    }

    /* ---- open CSV ---- */
    FILE *csv = fopen(csv_path, "w");
    if (!csv) {
        fprintf(stderr, "[FATAL] cannot open CSV: %s\n", csv_path);
        goto cleanup;
    }
    fprintf(csv, "phase,time_s,elapsed_s,write_count,read_count,"
            "gc_count,moved_pages,reclaimed_blocks,gc_write_pages,"
            "free_blocks,host_write_pages,waf,"
            "write_p99_us,read_p99_us,"
            "write_errors,read_errors,corrupt_count,nospc_errors\n");
    fflush(csv);

    /* =============================================================
     * PHASE 1: Fill device to fill_pct% capacity
     * ============================================================= */
    printf("[PHASE 1] Filling to %llu%% capacity...\n",
           (unsigned long long)fill_pct);

    uint64_t total_writes  = 0;
    uint64_t total_reads   = 0;
    uint64_t write_errors  = 0;
    uint64_t read_errors   = 0;
    uint64_t nospc_errors  = 0;
    uint64_t corrupt_count = 0;
    uint64_t written_lbas  = 0;
    uint32_t rng = SEED;

    uint64_t phase1_start = now_s();
    uint64_t last_csv_s   = phase1_start;

    for (uint64_t lba = 0; lba < fill_lbas && !g_stop; lba++) {
        uint64_t gen = 1;
        fill_pattern(wbuf, (uint32_t)lba, gen);
        int rc = nvme_uspace_write(&dev, 1, lba, 1, wbuf);
        if (rc == HFSSS_OK) {
            lba_gen[lba] = gen;
            total_writes++;
            written_lbas++;
        } else if (rc == HFSSS_ERR_NOSPC) {
            nospc_errors++;
        } else {
            write_errors++;
        }

        /* CSV tick every second */
        uint64_t t = now_s();
        if (t > last_csv_s) {
            last_csv_s = t;
            struct ftl_stats st;
            sssim_get_stats(&dev.sssim, &st);
            u64 free_blks = block_get_free_count(&dev.sssim.ftl.block_mgr);
            fprintf(csv, "fill,%llu,%llu,%llu,%llu,"
                    "%llu,%llu,%llu,%llu,"
                    "%llu,%llu,%.3f,"
                    "%llu,%llu,"
                    "%llu,%llu,%llu,%llu\n",
                    (unsigned long long)t,
                    (unsigned long long)(t - phase1_start),
                    (unsigned long long)total_writes,
                    (unsigned long long)total_reads,
                    (unsigned long long)st.gc_count,
                    (unsigned long long)st.moved_pages,
                    (unsigned long long)st.reclaimed_blocks,
                    (unsigned long long)st.gc_write_pages,
                    (unsigned long long)free_blks,
                    (unsigned long long)st.host_write_pages,
                    st.waf,
                    (unsigned long long)(lat_p99(&write_lat) / 1000),
                    (unsigned long long)(lat_p99(&read_lat) / 1000),
                    (unsigned long long)write_errors,
                    (unsigned long long)read_errors,
                    (unsigned long long)corrupt_count,
                    (unsigned long long)nospc_errors);
            fflush(csv);
        }
    }
    nvme_uspace_flush(&dev, 1);

    uint64_t phase1_elapsed = now_s() - phase1_start;
    printf("[PHASE 1] Complete: %llu LBAs written in %llus "
           "(%llu writes, %llu NOSPC, %llu errors)\n",
           (unsigned long long)written_lbas,
           (unsigned long long)phase1_elapsed,
           (unsigned long long)total_writes,
           (unsigned long long)nospc_errors,
           (unsigned long long)write_errors);

    /* =============================================================
     * PHASE 2: Sustained random overwrites under GC pressure
     * ============================================================= */
    printf("[PHASE 2] Random overwrite pressure for %ds...\n", duration_s);

    uint64_t phase2_start   = now_s();
    uint64_t phase2_deadline = phase2_start + (uint64_t)duration_s;
    last_csv_s = phase2_start;

    uint64_t phase2_writes = 0;
    uint64_t phase2_reads  = 0;

    while (!g_stop && now_s() < phase2_deadline) {
        for (int i = 0; i < IOS_PER_BATCH && !g_stop &&
             now_s() < phase2_deadline; i++) {

            rng = lcg(rng);
            uint64_t lba = rng % total_lbas;

            /* 10% reads, 90% writes — bias toward GC pressure */
            rng = lcg(rng);
            bool do_read = (written_lbas > 0) &&
                           ((rng % 100) < 10) &&
                           (lba_gen[lba] > 0);

            if (do_read) {
                uint64_t t0 = get_time_ns();
                int rc = nvme_uspace_read(&dev, 1, lba, 1, rbuf);
                uint64_t lat_ns = get_time_ns() - t0;
                lat_record(&read_lat, lat_ns);

                if (rc != HFSSS_OK) {
                    read_errors++;
                } else {
                    total_reads++;
                    phase2_reads++;
                    if (!verify_pattern(rbuf, (uint32_t)lba, lba_gen[lba])) {
                        corrupt_count++;
                        fprintf(stderr,
                            "[CORRUPT] LBA=%llu gen=%llu "
                            "expected[0]=0x%08X got[0]=0x%08X\n",
                            (unsigned long long)lba,
                            (unsigned long long)lba_gen[lba],
                            ((uint32_t *)wbuf)[0],
                            ((uint32_t *)rbuf)[0]);
                    }
                }
            } else {
                uint64_t gen = lba_gen[lba] + 1;
                fill_pattern(wbuf, (uint32_t)lba, gen);

                uint64_t t0 = get_time_ns();
                int rc = nvme_uspace_write(&dev, 1, lba, 1, wbuf);
                uint64_t lat_ns = get_time_ns() - t0;
                lat_record(&write_lat, lat_ns);

                if (rc == HFSSS_OK) {
                    lba_gen[lba] = gen;
                    total_writes++;
                    phase2_writes++;
                    if (gen == 1) written_lbas++;
                } else if (rc == HFSSS_ERR_NOSPC) {
                    nospc_errors++;
                } else {
                    write_errors++;
                }
            }
        }

        /* Flush every 64 batches */
        if ((phase2_writes + phase2_reads) % (64 * IOS_PER_BATCH) == 0) {
            nvme_uspace_flush(&dev, 1);
        }

        /* CSV tick every second */
        uint64_t t = now_s();
        if (t > last_csv_s) {
            last_csv_s = t;
            struct ftl_stats st;
            sssim_get_stats(&dev.sssim, &st);
            u64 free_blks = block_get_free_count(&dev.sssim.ftl.block_mgr);

            u64 gc_count_raw, moved_raw, reclaimed_raw, gc_wr_raw;
            gc_get_stats(&dev.sssim.ftl.gc,
                         &gc_count_raw, &moved_raw,
                         &reclaimed_raw, &gc_wr_raw);

            fprintf(csv, "pressure,%llu,%llu,%llu,%llu,"
                    "%llu,%llu,%llu,%llu,"
                    "%llu,%llu,%.3f,"
                    "%llu,%llu,"
                    "%llu,%llu,%llu,%llu\n",
                    (unsigned long long)t,
                    (unsigned long long)(t - phase2_start),
                    (unsigned long long)total_writes,
                    (unsigned long long)total_reads,
                    (unsigned long long)gc_count_raw,
                    (unsigned long long)moved_raw,
                    (unsigned long long)reclaimed_raw,
                    (unsigned long long)gc_wr_raw,
                    (unsigned long long)free_blks,
                    (unsigned long long)st.host_write_pages,
                    st.waf,
                    (unsigned long long)(lat_p99(&write_lat) / 1000),
                    (unsigned long long)(lat_p99(&read_lat) / 1000),
                    (unsigned long long)write_errors,
                    (unsigned long long)read_errors,
                    (unsigned long long)corrupt_count,
                    (unsigned long long)nospc_errors);
            fflush(csv);

            /* Console progress */
            printf("[%s | %4llus] wr=%llu rd=%llu gc=%llu free=%llu "
                   "waf=%.2f w_p99=%lluus nospc=%llu corrupt=%llu\n",
                   now_ts(),
                   (unsigned long long)(t - phase2_start),
                   (unsigned long long)phase2_writes,
                   (unsigned long long)phase2_reads,
                   (unsigned long long)gc_count_raw,
                   (unsigned long long)free_blks,
                   st.waf,
                   (unsigned long long)(lat_p99(&write_lat) / 1000),
                   (unsigned long long)nospc_errors,
                   (unsigned long long)corrupt_count);
        }
    }

    /* =============================================================
     * PHASE 3: Final flush + full verify sweep
     * ============================================================= */
    printf("\n[PHASE 3] Final flush + full verify sweep...\n");
    nvme_uspace_flush(&dev, 1);

    uint64_t verified = 0, final_corrupt = 0;
    uint64_t dbg_rerr_printed = 0;
    for (uint64_t lba = 0; lba < total_lbas; lba++) {
        if (lba_gen[lba] == 0) continue;
        int rc = nvme_uspace_read(&dev, 1, lba, 1, rbuf);
        if (rc != HFSSS_OK) {
            if (dbg_rerr_printed < 5) {
                fprintf(stderr, "[READ_FAIL] lba=%llu gen=%llu rc=%d\n",
                        (unsigned long long)lba,
                        (unsigned long long)lba_gen[lba], rc);
                dbg_rerr_printed++;
            }
            read_errors++;
            continue;
        }
        total_reads++;
        verified++;
        if (!verify_pattern(rbuf, (uint32_t)lba, lba_gen[lba])) {
            final_corrupt++;
            if (final_corrupt <= 5) {
                fprintf(stderr, "[CORRUPT] final sweep LBA=%llu gen=%llu\n",
                        (unsigned long long)lba,
                        (unsigned long long)lba_gen[lba]);
            }
        }
    }

    /* ---- final stats ---- */
    uint64_t total_s = now_s() - phase2_start;
    struct ftl_stats final_stats;
    sssim_get_stats(&dev.sssim, &final_stats);
    u64 final_free = block_get_free_count(&dev.sssim.ftl.block_mgr);

    /* Final CSV row */
    uint64_t t_end = now_s();
    fprintf(csv, "final,%llu,%llu,%llu,%llu,"
            "%llu,%llu,%llu,%llu,"
            "%llu,%llu,%.3f,"
            "%llu,%llu,"
            "%llu,%llu,%llu,%llu\n",
            (unsigned long long)t_end,
            (unsigned long long)total_s,
            (unsigned long long)total_writes,
            (unsigned long long)total_reads,
            (unsigned long long)final_stats.gc_count,
            (unsigned long long)final_stats.moved_pages,
            (unsigned long long)final_stats.reclaimed_blocks,
            (unsigned long long)final_stats.gc_write_pages,
            (unsigned long long)final_free,
            (unsigned long long)final_stats.host_write_pages,
            final_stats.waf,
            (unsigned long long)(lat_p99(&write_lat) / 1000),
            (unsigned long long)(lat_p99(&read_lat) / 1000),
            (unsigned long long)write_errors,
            (unsigned long long)read_errors,
            (unsigned long long)(corrupt_count + final_corrupt),
            (unsigned long long)nospc_errors);
    fclose(csv);

    printf("\n========================================\n");
    printf("GC Pressure Stress Test Results\n");
    printf("========================================\n");
    printf("  Duration          : %llus (%llum %llus)\n",
           (unsigned long long)total_s,
           (unsigned long long)(total_s / 60),
           (unsigned long long)(total_s % 60));
    printf("  Phase 1 writes    : %llu (fill to %llu%%)\n",
           (unsigned long long)written_lbas,
           (unsigned long long)fill_pct);
    printf("  Phase 2 writes    : %llu\n", (unsigned long long)phase2_writes);
    printf("  Phase 2 reads     : %llu\n", (unsigned long long)phase2_reads);
    printf("  Total writes      : %llu\n", (unsigned long long)total_writes);
    printf("  Total reads       : %llu\n", (unsigned long long)total_reads);
    printf("  Write errors      : %llu\n", (unsigned long long)write_errors);
    printf("  NOSPC events      : %llu\n", (unsigned long long)nospc_errors);
    printf("  Read errors       : %llu\n", (unsigned long long)read_errors);
    printf("  Mid-run corrupt   : %llu\n", (unsigned long long)corrupt_count);
    printf("  Final corrupt     : %llu / %llu verified\n",
           (unsigned long long)final_corrupt,
           (unsigned long long)verified);
    printf("  Write P99 latency : %llu us\n",
           (unsigned long long)(lat_p99(&write_lat) / 1000));
    printf("  Read  P99 latency : %llu us\n",
           (unsigned long long)(lat_p99(&read_lat) / 1000));
    printf("  ----------------------------------------\n");
    printf("  GC cycles         : %llu\n",
           (unsigned long long)final_stats.gc_count);
    printf("  GC moved pages    : %llu\n",
           (unsigned long long)final_stats.moved_pages);
    printf("  GC reclaim blocks : %llu\n",
           (unsigned long long)final_stats.reclaimed_blocks);
    printf("  GC write pages    : %llu\n",
           (unsigned long long)final_stats.gc_write_pages);
    printf("  Host write pages  : %llu\n",
           (unsigned long long)final_stats.host_write_pages);
    printf("  Free blocks(end)  : %llu\n",
           (unsigned long long)final_free);
    printf("  WAF               : %.3f\n", final_stats.waf);
    printf("  Write IOPS        : %.0f\n",
           total_s > 0 ? (double)phase2_writes / total_s : 0.0);
    printf("  Read  IOPS        : %.0f\n",
           total_s > 0 ? (double)phase2_reads  / total_s : 0.0);
    printf("========================================\n");

    total_errors = write_errors + read_errors +
                    corrupt_count + final_corrupt;
    if (total_errors == 0) {
        printf("\n  [PASS] No errors detected. CSV: %s\n\n", csv_path);
    } else {
        printf("\n  [FAIL] %llu error(s) detected!\n\n",
               (unsigned long long)total_errors);
    }

cleanup:
    free(lba_gen);
    free(wbuf);
    free(rbuf);
    nvme_uspace_delete_io_sq(&dev, 1);
    nvme_uspace_delete_io_cq(&dev, 1);
    nvme_uspace_dev_stop(&dev);
    nvme_uspace_dev_cleanup(&dev);
    return (total_errors == 0) ? 0 : 1;
}
