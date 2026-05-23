/*
 * stress_blackbox_heavy.c — Configurable mixed R/W black-box stress test
 * with detailed CSV logging, latency histogram, and multi-phase ratio sweeps.
 *
 * Exercises the full NVMe → FTL → NAND stack under sustained mixed load.
 * Supports single-ratio or sweep mode (multiple read ratios in sequence).
 * Logs per-second GC/WAF/latency metrics to CSV for offline analysis.
 *
 * Usage:
 *   ./stress_blackbox_heavy [read_ratio] [duration_s] [csv_path]
 *   read_ratio = -1 : sweep mode (0→30→50→70→90%)
 *   read_ratio = 0..100 : single fixed ratio
 *   Defaults: sweep mode, 120s per phase, stress_blackbox_heavy.csv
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
#define SWEEP_SEC_PER_PHASE 120
#define PROGRESS_INTERVAL  10
#define LATENCY_WINDOW     2000
#define LATENCY_BUCKETS    16
#define SEED               0xFEEDC0DEu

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
 * Latency ring + histogram
 * ------------------------------------------------------------- */
struct latency_ring {
    uint64_t buf[LATENCY_WINDOW];
    uint32_t head;
    uint32_t count;
};

static void lat_init(struct latency_ring *r) { memset(r, 0, sizeof(*r)); }

static void lat_record(struct latency_ring *r, uint64_t ns) {
    r->buf[r->head] = ns;
    r->head = (r->head + 1) % LATENCY_WINDOW;
    if (r->count < LATENCY_WINDOW) r->count++;
}

static uint64_t lat_p99(struct latency_ring *r) {
    if (r->count == 0) return 0;
    uint64_t copy[LATENCY_WINDOW];
    memcpy(copy, r->buf, r->count * sizeof(uint64_t));
    for (uint32_t i = 1; i < r->count; i++) {
        uint64_t v = copy[i];
        int32_t j = (int32_t)i - 1;
        while (j >= 0 && copy[j] > v) { copy[j + 1] = copy[j]; j--; }
        copy[j + 1] = v;
    }
    uint32_t idx = (uint32_t)(r->count * 0.99);
    if (idx >= r->count) idx = r->count - 1;
    return copy[idx];
}

/* Bucket edges in microseconds: 1, 2, 5, 10, 20, 50, 100, 200, 500,
 * 1000, 2000, 5000, 10000, 20000, 50000, 100000 */
static const uint64_t lat_bucket_us[LATENCY_BUCKETS] = {
    1, 2, 5, 10, 20, 50, 100, 200, 500,
    1000, 2000, 5000, 10000, 20000, 50000, 100000
};

struct lat_histogram {
    uint64_t buckets[LATENCY_BUCKETS];
    uint64_t above_max;
    uint64_t total_samples;
    uint64_t total_ns;
};

static void hist_init(struct lat_histogram *h) { memset(h, 0, sizeof(*h)); }

static void hist_record(struct lat_histogram *h, uint64_t ns) {
    h->total_samples++;
    h->total_ns += ns;
    uint64_t us = ns / 1000;
    int b;
    for (b = 0; b < LATENCY_BUCKETS; b++) {
        if (us <= lat_bucket_us[b]) { h->buckets[b]++; return; }
    }
    h->above_max++;
}

static void hist_print(FILE *f, const struct lat_histogram *h, const char *label) {
    fprintf(f, "# %s latency histogram (samples=%llu, avg=%.1fus)\n",
            label, (unsigned long long)h->total_samples,
            h->total_samples > 0 ? (double)h->total_ns / h->total_samples / 1000.0 : 0.0);
    fprintf(f, "# bucket_us,count,cumulative_pct\n");
    uint64_t cum = 0;
    for (int b = 0; b < LATENCY_BUCKETS; b++) {
        cum += h->buckets[b];
        double pct = h->total_samples > 0 ?
                     100.0 * (double)cum / h->total_samples : 0.0;
        fprintf(f, "%llu,%llu,%.1f\n",
                (unsigned long long)lat_bucket_us[b],
                (unsigned long long)h->buckets[b], pct);
    }
    fprintf(f, "inf,%llu,100.0\n", (unsigned long long)h->above_max);
}

/* ---------------------------------------------------------------
 * Phase runner: one ratio for a fixed duration
 * ------------------------------------------------------------- */
struct phase_result {
    uint64_t writes;
    uint64_t reads;
    uint64_t write_errors;
    uint64_t read_errors;
    uint64_t nospc_errors;
    uint64_t corrupt_count;
    uint64_t gc_count;
    uint64_t moved_pages;
    uint64_t reclaimed_blocks;
    double   waf;
    uint64_t write_p99_us;
    uint64_t read_p99_us;
    double   elapsed_s;
};

static void run_phase(struct nvme_uspace_dev *dev, uint64_t total_lbas,
                      uint64_t *lba_gen, uint64_t *written_lbas,
                      uint8_t *wbuf, uint8_t *rbuf,
                      int read_ratio, int duration_s,
                      struct phase_result *result,
                      struct lat_histogram *w_hist, struct lat_histogram *r_hist,
                      struct latency_ring *w_lat, struct latency_ring *r_lat,
                      FILE *csv)
{
    memset(result, 0, sizeof(*result));
    hist_init(w_hist);
    hist_init(r_hist);

    uint64_t start_s = now_s();
    uint64_t deadline = start_s + (uint64_t)duration_s;
    uint32_t rng = SEED ^ (uint32_t)read_ratio;

    uint64_t last_prog = start_s;
    uint64_t batch_num = 0;

    while (!g_stop && now_s() < deadline) {
        for (int i = 0; i < IOS_PER_BATCH && !g_stop &&
             now_s() < deadline; i++) {

            rng = lcg(rng);
            uint64_t lba = rng % total_lbas;

            rng = lcg(rng);
            bool do_read = (*written_lbas > 0) &&
                           ((rng % 100) < (uint32_t)read_ratio) &&
                           (lba_gen[lba] > 0);

            if (do_read) {
                uint64_t t0 = get_time_ns();
                int rc = nvme_uspace_read(dev, 1, lba, 1, rbuf);
                uint64_t lat_ns = get_time_ns() - t0;
                lat_record(r_lat, lat_ns);
                hist_record(r_hist, lat_ns);

                if (rc != HFSSS_OK) {
                    result->read_errors++;
                } else {
                    result->reads++;
                    if (!verify_pattern(rbuf, (uint32_t)lba, lba_gen[lba])) {
                        result->corrupt_count++;
                        if (result->corrupt_count <= 3) {
                            fprintf(stderr,
                                "[CORRUPT] r%%=%d LBA=%llu gen=%llu\n",
                                read_ratio,
                                (unsigned long long)lba,
                                (unsigned long long)lba_gen[lba]);
                        }
                    }
                }
            } else {
                uint64_t gen = lba_gen[lba] + 1;
                fill_pattern(wbuf, (uint32_t)lba, gen);

                uint64_t t0 = get_time_ns();
                int rc = nvme_uspace_write(dev, 1, lba, 1, wbuf);
                uint64_t lat_ns = get_time_ns() - t0;
                lat_record(w_lat, lat_ns);
                hist_record(w_hist, lat_ns);

                if (rc == HFSSS_OK) {
                    lba_gen[lba] = gen;
                    result->writes++;
                    if (gen == 1) (*written_lbas)++;
                } else if (rc == HFSSS_ERR_NOSPC) {
                    result->nospc_errors++;
                } else {
                    result->write_errors++;
                }
            }
        }
        batch_num++;

        if (batch_num % 128 == 0) {
            nvme_uspace_flush(dev, 1);
        }

        /* CSV tick every second */
        uint64_t t = now_s();
        if (t > last_prog) {
            last_prog = t;
            struct ftl_stats st;
            sssim_get_stats(&dev->sssim, &st);
            u64 free_blks = block_get_free_count(&dev->sssim.ftl.block_mgr);

            if (csv) {
                uint64_t total_writes = result->writes;
                uint64_t total_reads  = result->reads;
                fprintf(csv, "r%d,%llu,%llu,%llu,%llu,"
                        "%llu,%llu,%llu,"
                        "%llu,%llu,%.3f,"
                        "%llu,%llu,"
                        "%llu,%llu,%llu,%llu\n",
                        read_ratio,
                        (unsigned long long)t,
                        (unsigned long long)(t - start_s),
                        (unsigned long long)total_writes,
                        (unsigned long long)total_reads,
                        (unsigned long long)st.gc_count,
                        (unsigned long long)st.moved_pages,
                        (unsigned long long)st.reclaimed_blocks,
                        (unsigned long long)free_blks,
                        (unsigned long long)st.host_write_pages,
                        st.waf,
                        (unsigned long long)(lat_p99(w_lat) / 1000),
                        (unsigned long long)(lat_p99(r_lat) / 1000),
                        (unsigned long long)result->write_errors,
                        (unsigned long long)result->read_errors,
                        (unsigned long long)result->corrupt_count,
                        (unsigned long long)result->nospc_errors);
                fflush(csv);
            }

            /* Console progress */
            uint64_t elapsed = t - start_s;
            struct ftl_stats st2;
            sssim_get_stats(&dev->sssim, &st2);
            printf("  [r=%-3d%% | %4llus] wr=%llu rd=%llu gc=%llu "
                   "waf=%.2f w_p99=%lluus nospc=%llu corrupt=%llu\n",
                   read_ratio,
                   (unsigned long long)elapsed,
                   (unsigned long long)result->writes,
                   (unsigned long long)result->reads,
                   (unsigned long long)st2.gc_count,
                   st2.waf,
                   (unsigned long long)(lat_p99(w_lat) / 1000),
                   (unsigned long long)result->nospc_errors,
                   (unsigned long long)result->corrupt_count);
        }
    }

    nvme_uspace_flush(dev, 1);

    /* Populate result */
    result->elapsed_s = (double)(now_s() - start_s);
    result->write_p99_us = lat_p99(w_lat) / 1000;
    result->read_p99_us  = lat_p99(r_lat) / 1000;

    struct ftl_stats st;
    sssim_get_stats(&dev->sssim, &st);
    result->gc_count        = st.gc_count;
    result->moved_pages     = st.moved_pages;
    result->reclaimed_blocks = st.reclaimed_blocks;
    result->waf             = st.waf;
}

/* ---------------------------------------------------------------
 * main
 * ------------------------------------------------------------- */
int main(int argc, char *argv[]) {
    signal(SIGINT, handle_sigint);

    int  read_ratio  = -1;   /* -1 = sweep mode */
    int  duration_s  = 0;    /* 0 = default per phase */
    const char *csv_path = "stress_blackbox_heavy.csv";

    if (argc >= 2) read_ratio = atoi(argv[1]);
    if (argc >= 3) duration_s = atoi(argv[2]);
    if (argc >= 4) csv_path   = argv[3];

    bool sweep_mode = (read_ratio < 0 || read_ratio > 100);
    if (!sweep_mode && duration_s <= 0) duration_s = 300;
    if (sweep_mode && duration_s <= 0)  duration_s = SWEEP_SEC_PER_PHASE;

    printf("========================================\n");
    printf("HFSSS Black-Box Heavy Mixed R/W Stress Test\n");
    printf("========================================\n");
    printf("Started : %s\n", now_ts());
    if (sweep_mode) {
        printf("Mode    : sweep (0%%→30%%→50%%→70%%→90%% reads)\n");
        printf("Per-phase duration: %ds\n", duration_s);
    } else {
        printf("Mode    : fixed %d%% reads / %d%% writes\n",
               read_ratio, 100 - read_ratio);
        printf("Duration: %ds\n", duration_s);
    }
    printf("CSV     : %s\n", csv_path);
    printf("LBA size: %d bytes\n", LBA_SIZE);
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

    printf("[INFO] Device capacity: %llu LBAs (%llu MB)\n",
           (unsigned long long)total_lbas,
           (unsigned long long)(total_lbas * LBA_SIZE / (1024*1024)));

    uint64_t total_errors = 1;
    FILE *csv = NULL;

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
    csv = fopen(csv_path, "w");
    if (!csv) {
        fprintf(stderr, "[FATAL] cannot open CSV: %s\n", csv_path);
        goto cleanup;
    }
    fprintf(csv, "phase,time_s,elapsed_s,write_count,read_count,"
            "gc_count,moved_pages,reclaimed_blocks,"
            "free_blocks,host_write_pages,waf,"
            "write_p99_us,read_p99_us,"
            "write_errors,read_errors,corrupt_count,nospc_errors\n");
    fflush(csv);

    /* ---- Warm-up: fill 80% of LBAs ---- */
    printf("[WARMUP] Sequential fill to 80%% capacity...\n");
    uint64_t fill_lbas  = total_lbas * 80 / 100;
    uint64_t written_lbas = 0;
    uint64_t fill_writes = 0;
    uint64_t fill_errors = 0;
    uint64_t fill_nospc  = 0;

    for (uint64_t lba = 0; lba < fill_lbas && !g_stop; lba++) {
        fill_pattern(wbuf, (uint32_t)lba, 1);
        int rc = nvme_uspace_write(&dev, 1, lba, 1, wbuf);
        if (rc == HFSSS_OK) {
            lba_gen[lba] = 1;
            fill_writes++;
            written_lbas++;
        } else if (rc == HFSSS_ERR_NOSPC) {
            fill_nospc++;
        } else {
            fill_errors++;
        }
    }
    nvme_uspace_flush(&dev, 1);
    printf("[WARMUP] Complete: %llu LBAs written (%llu NOSPC, %llu errors)\n",
           (unsigned long long)fill_writes,
           (unsigned long long)fill_nospc,
           (unsigned long long)fill_errors);

    /* ---- Stress phases ---- */
    total_errors = 0;
    static const int sweep_ratios[] = {0, 30, 50, 70, 90};
    static const char *sweep_names[] = {"write-only", "read-30", "read-50",
                                         "read-70", "read-90"};
    int num_phases = sweep_mode ? 5 : 1;
    int ratios[5];
    if (sweep_mode) {
        memcpy(ratios, sweep_ratios, sizeof(sweep_ratios));
    } else {
        ratios[0] = read_ratio;
    }

    struct phase_result results[5];
    struct lat_histogram w_hists[5], r_hists[5];

    for (int p = 0; p < num_phases && !g_stop; p++) {
        printf("\n[PHASE %d/%d] %d%% reads (%s) for %ds...\n",
               p + 1, num_phases, ratios[p],
               sweep_mode ? sweep_names[p] : "fixed",
               duration_s);

        /* Reset latency tracks per phase */
        lat_init(&write_lat);
        lat_init(&read_lat);

        run_phase(&dev, total_lbas, lba_gen, &written_lbas,
                  wbuf, rbuf, ratios[p], duration_s,
                  &results[p], &w_hists[p], &r_hists[p],
                  &write_lat, &read_lat, csv);

        printf("[PHASE %d/%d] Result: wr=%llu rd=%llu waf=%.2f "
               "w_p99=%lluus r_p99=%lluus corrupt=%llu nospc=%llu\n",
               p + 1, num_phases,
               (unsigned long long)results[p].writes,
               (unsigned long long)results[p].reads,
               results[p].waf,
               (unsigned long long)results[p].write_p99_us,
               (unsigned long long)results[p].read_p99_us,
               (unsigned long long)results[p].corrupt_count,
               (unsigned long long)results[p].nospc_errors);

        total_errors += results[p].write_errors +
                         results[p].read_errors +
                         results[p].corrupt_count;
    }

    /* ---- Final full verify sweep ---- */
    printf("\n[VERIFY] Full sweep...\n");
    nvme_uspace_flush(&dev, 1);

    uint64_t verified = 0, final_corrupt = 0;
    uint64_t dbg_printed = 0;
    for (uint64_t lba = 0; lba < total_lbas; lba++) {
        if (lba_gen[lba] == 0) continue;
        int rc = nvme_uspace_read(&dev, 1, lba, 1, rbuf);
        if (rc != HFSSS_OK) {
            if (dbg_printed < 5) {
                fprintf(stderr, "[READ_FAIL] lba=%llu gen=%llu rc=%d\n",
                        (unsigned long long)lba,
                        (unsigned long long)lba_gen[lba], rc);
                dbg_printed++;
            }
            total_errors++;
            continue;
        }
        verified++;
        if (!verify_pattern(rbuf, (uint32_t)lba, lba_gen[lba])) {
            final_corrupt++;
            if (final_corrupt <= 5) {
                fprintf(stderr, "[CORRUPT] final LBA=%llu gen=%llu\n",
                        (unsigned long long)lba,
                        (unsigned long long)lba_gen[lba]);
            }
        }
    }
    total_errors += final_corrupt;

    /* ---- Final report ---- */
    struct ftl_stats final_stats;
    sssim_get_stats(&dev.sssim, &final_stats);
    u64 final_free = block_get_free_count(&dev.sssim.ftl.block_mgr);

    printf("\n========================================\n");
    printf("Black-Box Heavy Stress Test Results\n");
    printf("========================================\n");
    if (sweep_mode) {
        printf("  Mode: sweep, %ds per phase\n", duration_s);
        for (int p = 0; p < num_phases; p++) {
            printf("  Phase %d (r=%-3d%%): wr=%llu rd=%llu waf=%.2f "
                   "w_p99=%lluus r_p99=%lluus\n",
                   p + 1, ratios[p],
                   (unsigned long long)results[p].writes,
                   (unsigned long long)results[p].reads,
                   results[p].waf,
                   (unsigned long long)results[p].write_p99_us,
                   (unsigned long long)results[p].read_p99_us);
        }
    } else {
        printf("  Mode: fixed, %d%% reads\n", read_ratio);
        printf("  Writes      : %llu\n", (unsigned long long)results[0].writes);
        printf("  Reads       : %llu\n", (unsigned long long)results[0].reads);
        printf("  WAF         : %.3f\n", results[0].waf);
        printf("  Write P99   : %llu us\n",
               (unsigned long long)results[0].write_p99_us);
        printf("  Read  P99   : %llu us\n",
               (unsigned long long)results[0].read_p99_us);
    }
    printf("  ----------------------------------------\n");
    printf("  Final verify : %llu verified, %llu corrupt\n",
           (unsigned long long)verified,
           (unsigned long long)final_corrupt);
    printf("  Total errors : %llu\n", (unsigned long long)total_errors);
    printf("  Final GC     : %llu cycles, %llu moved, WAF=%.3f\n",
           (unsigned long long)final_stats.gc_count,
           (unsigned long long)final_stats.moved_pages,
           final_stats.waf);
    printf("  Free blocks  : %llu\n", (unsigned long long)final_free);
    printf("========================================\n");

    /* ---- Write latency histograms ---- */
    char hist_path[256];
    snprintf(hist_path, sizeof(hist_path), "%s.hist", csv_path);
    FILE *hf = fopen(hist_path, "w");
    if (hf) {
        for (int p = 0; p < num_phases; p++) {
            char label[64];
            if (sweep_mode) {
                snprintf(label, sizeof(label), "%s", sweep_names[p]);
            } else {
                snprintf(label, sizeof(label), "r%d", read_ratio);
            }
            fprintf(hf, "# Phase %d: %s\n", p + 1, label);
            hist_print(hf, &w_hists[p], "write");
            fprintf(hf, "\n");
            hist_print(hf, &r_hists[p], "read");
            fprintf(hf, "\n\n");
        }
        fclose(hf);
        printf("  Histograms   : %s\n", hist_path);
    }

    if (total_errors == 0) {
        printf("\n  [PASS] No errors. CSV: %s\n\n", csv_path);
    } else {
        printf("\n  [FAIL] %llu error(s)!\n\n",
               (unsigned long long)total_errors);
    }

cleanup:
    if (csv) fclose(csv);
    free(lba_gen);
    free(wbuf);
    free(rbuf);
    nvme_uspace_delete_io_sq(&dev, 1);
    nvme_uspace_delete_io_cq(&dev, 1);
    nvme_uspace_dev_stop(&dev);
    nvme_uspace_dev_cleanup(&dev);
    return (total_errors == 0) ? 0 : 1;
}
