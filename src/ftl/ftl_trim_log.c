#include "ftl/ftl_trim_log.h"

#include <stdlib.h>
#include <string.h>

static u64 trim_range_end(const struct ftl_trim_range *range)
{
    return range->start_lba + range->count;
}

static bool trim_ranges_touch_or_overlap(u64 a_start, u64 a_end,
                                         u64 b_start, u64 b_end)
{
    return a_start <= b_end && b_start <= a_end;
}

int ftl_trim_log_init(struct ftl_trim_log *log, u64 capacity)
{
    int ret;

    if (!log || capacity == 0) {
        return HFSSS_ERR_INVAL;
    }

    memset(log, 0, sizeof(*log));
    log->ranges = calloc(capacity, sizeof(*log->ranges));
    if (!log->ranges) {
        return HFSSS_ERR_NOMEM;
    }

    ret = mutex_init(&log->lock);
    if (ret != HFSSS_OK) {
        free(log->ranges);
        memset(log, 0, sizeof(*log));
        return ret;
    }

    log->capacity = capacity;
    log->initialized = true;
    return HFSSS_OK;
}

void ftl_trim_log_cleanup(struct ftl_trim_log *log)
{
    if (!log || !log->initialized) {
        return;
    }

    free(log->ranges);
    mutex_cleanup(&log->lock);
    memset(log, 0, sizeof(*log));
}

int ftl_trim_log_append(struct ftl_trim_log *log, u64 start_lba, u64 count)
{
    u64 new_start = start_lba;
    u64 new_end;
    u64 insert_at = 0;

    if (!log || !log->initialized || count == 0) {
        return HFSSS_ERR_INVAL;
    }
    if (__builtin_add_overflow(start_lba, count, &new_end)) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&log->lock, 0);

    while (insert_at < log->count) {
        struct ftl_trim_range *range = &log->ranges[insert_at];
        u64 range_end = trim_range_end(range);

        if (trim_ranges_touch_or_overlap(new_start, new_end,
                                         range->start_lba, range_end)) {
            if (range->start_lba < new_start)
                new_start = range->start_lba;
            if (range_end > new_end)
                new_end = range_end;

            memmove(&log->ranges[insert_at], &log->ranges[insert_at + 1],
                    (log->count - insert_at - 1) * sizeof(log->ranges[0]));
            log->count--;
            continue;
        }

        if (range->start_lba > new_start)
            break;
        insert_at++;
    }

    if (log->count == log->capacity) {
        log->dropped_ranges++;
        mutex_unlock(&log->lock);
        return HFSSS_ERR_NOSPC;
    }

    memmove(&log->ranges[insert_at + 1], &log->ranges[insert_at],
            (log->count - insert_at) * sizeof(log->ranges[0]));
    log->ranges[insert_at].start_lba = new_start;
    log->ranges[insert_at].count = new_end - new_start;
    log->count++;

    mutex_unlock(&log->lock);
    return HFSSS_OK;
}

int ftl_trim_log_snapshot(struct ftl_trim_log *log,
                          struct ftl_trim_range *out,
                          u64 out_capacity, u64 *count_out)
{
    u64 to_copy;

    if (count_out) {
        *count_out = 0;
    }
    if (!log || !log->initialized || (!out && out_capacity > 0)) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&log->lock, 0);
    to_copy = log->count < out_capacity ? log->count : out_capacity;
    if (to_copy > 0) {
        memcpy(out, log->ranges, to_copy * sizeof(out[0]));
    }
    mutex_unlock(&log->lock);

    if (count_out) {
        *count_out = to_copy;
    }
    return HFSSS_OK;
}
