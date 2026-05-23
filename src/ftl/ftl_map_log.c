#include "ftl/ftl_map_log.h"

#include <stdlib.h>
#include <string.h>

int ftl_map_log_init(struct ftl_map_log *log, u64 capacity)
{
    int ret;

    if (!log || capacity == 0) {
        return HFSSS_ERR_INVAL;
    }

    memset(log, 0, sizeof(*log));
    log->records = calloc(capacity, sizeof(*log->records));
    if (!log->records) {
        return HFSSS_ERR_NOMEM;
    }

    ret = mutex_init(&log->lock);
    if (ret != HFSSS_OK) {
        free(log->records);
        memset(log, 0, sizeof(*log));
        return ret;
    }

    log->capacity = capacity;
    log->next_seq = 1;
    log->initialized = true;
    return HFSSS_OK;
}

void ftl_map_log_cleanup(struct ftl_map_log *log)
{
    if (!log || !log->initialized) {
        return;
    }

    free(log->records);
    mutex_cleanup(&log->lock);
    memset(log, 0, sizeof(*log));
}

int ftl_map_log_append(struct ftl_map_log *log, enum ftl_map_log_op op,
                       u64 lba, union ppn old_ppn, union ppn new_ppn,
                       u64 *seq_out)
{
    u64 seq;
    u64 idx;

    if (!log || !log->initialized) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&log->lock, 0);

    seq = log->next_seq++;
    idx = (seq - 1) % log->capacity;
    if (log->count == log->capacity) {
        log->lost_count++;
    } else {
        log->count++;
    }

    log->records[idx].seq = seq;
    log->records[idx].op = op;
    log->records[idx].lba = lba;
    log->records[idx].old_ppn = old_ppn;
    log->records[idx].new_ppn = new_ppn;

    mutex_unlock(&log->lock);

    if (seq_out) {
        *seq_out = seq;
    }
    return HFSSS_OK;
}

int ftl_map_log_snapshot(struct ftl_map_log *log,
                         struct ftl_map_log_record *out,
                         u64 out_capacity, u64 *count_out,
                         u64 *lost_count_out)
{
    u64 available;
    u64 to_copy;
    u64 first_seq;

    if (count_out) {
        *count_out = 0;
    }
    if (lost_count_out) {
        *lost_count_out = 0;
    }
    if (!log || !log->initialized || (!out && out_capacity > 0)) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&log->lock, 0);

    available = log->count;
    to_copy = available < out_capacity ? available : out_capacity;
    if (lost_count_out) {
        *lost_count_out = log->lost_count;
    }

    first_seq = log->next_seq - available;
    first_seq += available - to_copy;

    for (u64 i = 0; i < to_copy; i++) {
        u64 seq = first_seq + i;
        u64 idx = (seq - 1) % log->capacity;
        out[i] = log->records[idx];
    }

    mutex_unlock(&log->lock);

    if (count_out) {
        *count_out = to_copy;
    }
    return HFSSS_OK;
}
