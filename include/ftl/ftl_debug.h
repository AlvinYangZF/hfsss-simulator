#ifndef __HFSSS_FTL_DEBUG_H
#define __HFSSS_FTL_DEBUG_H

#include "common/common.h"

struct ftl_mt_ctx;

struct ftl_debug_snapshot {
    u32 mutation_worker_id;
    u32 read_worker_count;
    u32 open_host_streams;
    u64 map_log_records;
    u64 map_log_lost_records;
    u64 trim_log_ranges;
};

int ftl_debug_snapshot_mt(struct ftl_mt_ctx *ctx,
                          struct ftl_debug_snapshot *out);

#endif /* __HFSSS_FTL_DEBUG_H */
