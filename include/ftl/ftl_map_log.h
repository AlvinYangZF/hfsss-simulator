#ifndef __HFSSS_FTL_MAP_LOG_H
#define __HFSSS_FTL_MAP_LOG_H

#include "common/common.h"
#include "common/mutex.h"
#include "ftl/mapping.h"

enum ftl_map_log_op {
    FTL_MAP_LOG_WRITE = 0,
    FTL_MAP_LOG_TRIM = 1,
    FTL_MAP_LOG_GC_REMAP = 2,
    FTL_MAP_LOG_GC_SKIP = 3,
};

struct ftl_map_log_record {
    u64 seq;
    enum ftl_map_log_op op;
    u64 lba;
    union ppn old_ppn;
    union ppn new_ppn;
};

struct ftl_map_log {
    struct ftl_map_log_record *records;
    u64 capacity;
    u64 count;
    u64 next_seq;
    u64 lost_count;
    struct mutex lock;
    bool initialized;
};

int  ftl_map_log_init(struct ftl_map_log *log, u64 capacity);
void ftl_map_log_cleanup(struct ftl_map_log *log);
int  ftl_map_log_append(struct ftl_map_log *log, enum ftl_map_log_op op,
                        u64 lba, union ppn old_ppn, union ppn new_ppn,
                        u64 *seq_out);
int  ftl_map_log_snapshot(struct ftl_map_log *log,
                          struct ftl_map_log_record *out,
                          u64 out_capacity, u64 *count_out,
                          u64 *lost_count_out);

#endif /* __HFSSS_FTL_MAP_LOG_H */
