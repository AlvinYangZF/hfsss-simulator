#ifndef HFSSS_TESTS_STRESS_COMMON_H
#define HFSSS_TESTS_STRESS_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef STRESS_LATENCY_WINDOW
#define STRESS_LATENCY_WINDOW 1000
#endif

static inline uint64_t stress_now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec;
}

static inline const char *stress_now_ts(void)
{
    static char buf[16];
    time_t t = time(NULL);
    struct tm *tm_info = localtime(&t);
    strftime(buf, sizeof(buf), "%H:%M:%S", tm_info);
    return buf;
}

static inline uint32_t stress_lcg(uint32_t state)
{
    return state * 1664525u + 1013904223u;
}

static inline void stress_fill_pattern(void *buf, size_t len,
                                       uint32_t lba_idx, uint64_t gen)
{
    uint32_t *p = (uint32_t *)buf;
    size_t words = len / sizeof(*p);
    uint32_t s = (uint32_t)(lba_idx ^ (gen * 0x9e3779b9u));

    for (size_t i = 0; i < words; i++) {
        s = stress_lcg(s);
        p[i] = s;
    }
}

static inline bool stress_verify_pattern(const void *buf, size_t len,
                                         uint32_t lba_idx, uint64_t gen)
{
    const uint32_t *p = (const uint32_t *)buf;
    size_t words = len / sizeof(*p);
    uint32_t s = (uint32_t)(lba_idx ^ (gen * 0x9e3779b9u));

    for (size_t i = 0; i < words; i++) {
        s = stress_lcg(s);
        if (p[i] != s) {
            return false;
        }
    }
    return true;
}

struct stress_latency_ring {
    uint64_t buf[STRESS_LATENCY_WINDOW];
    uint32_t head;
    uint32_t count;
};

static inline void stress_lat_init(struct stress_latency_ring *r)
{
    memset(r, 0, sizeof(*r));
}

static inline void stress_lat_record(struct stress_latency_ring *r, uint64_t ns)
{
    r->buf[r->head] = ns;
    r->head = (r->head + 1) % STRESS_LATENCY_WINDOW;
    if (r->count < STRESS_LATENCY_WINDOW) {
        r->count++;
    }
}

static int stress_u64_cmp(const void *a, const void *b)
{
    uint64_t av = *(const uint64_t *)a;
    uint64_t bv = *(const uint64_t *)b;

    return (av > bv) - (av < bv);
}

static inline uint64_t stress_lat_p99(const struct stress_latency_ring *r)
{
    if (r->count == 0) {
        return 0;
    }

    uint64_t copy[STRESS_LATENCY_WINDOW];
    memcpy(copy, r->buf, r->count * sizeof(copy[0]));
    qsort(copy, r->count, sizeof(copy[0]), stress_u64_cmp);

    uint32_t idx = (r->count * 99) / 100;
    if (idx >= r->count) {
        idx = r->count - 1;
    }
    return copy[idx];
}

#ifdef STRESS_ENABLE_HISTOGRAM
#define STRESS_LATENCY_BUCKETS 16

static const uint64_t stress_lat_bucket_us[STRESS_LATENCY_BUCKETS] = {
    1, 2, 5, 10, 20, 50, 100, 200, 500,
    1000, 2000, 5000, 10000, 20000, 50000, 100000
};

struct stress_lat_histogram {
    uint64_t buckets[STRESS_LATENCY_BUCKETS];
    uint64_t above_max;
    uint64_t total_samples;
    uint64_t total_ns;
};

static inline void stress_hist_init(struct stress_lat_histogram *h)
{
    memset(h, 0, sizeof(*h));
}

static inline void stress_hist_record(struct stress_lat_histogram *h, uint64_t ns)
{
    h->total_samples++;
    h->total_ns += ns;

    uint64_t us = ns / 1000;
    for (int b = 0; b < STRESS_LATENCY_BUCKETS; b++) {
        if (us <= stress_lat_bucket_us[b]) {
            h->buckets[b]++;
            return;
        }
    }
    h->above_max++;
}

static inline void stress_hist_print(FILE *f,
                                     const struct stress_lat_histogram *h,
                                     const char *label)
{
    fprintf(f, "# %s latency histogram (samples=%llu, avg=%.1fus)\n",
            label, (unsigned long long)h->total_samples,
            h->total_samples > 0 ?
            (double)h->total_ns / h->total_samples / 1000.0 : 0.0);
    fprintf(f, "# bucket_us,count,cumulative_pct\n");

    uint64_t cum = 0;
    for (int b = 0; b < STRESS_LATENCY_BUCKETS; b++) {
        cum += h->buckets[b];
        double pct = h->total_samples > 0 ?
                     100.0 * (double)cum / h->total_samples : 0.0;
        fprintf(f, "%llu,%llu,%.1f\n",
                (unsigned long long)stress_lat_bucket_us[b],
                (unsigned long long)h->buckets[b], pct);
    }
    fprintf(f, "inf,%llu,100.0\n", (unsigned long long)h->above_max);
}
#endif /* STRESS_ENABLE_HISTOGRAM */

#endif /* HFSSS_TESTS_STRESS_COMMON_H */
