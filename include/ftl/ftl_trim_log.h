#ifndef __HFSSS_FTL_TRIM_LOG_H
#define __HFSSS_FTL_TRIM_LOG_H

#include "common/common.h"
#include "common/mutex.h"

struct ftl_trim_range {
    u64 start_lba;
    u64 count;
};

struct ftl_trim_log {
    struct ftl_trim_range *ranges;
    u64 capacity;
    u64 count;
    u64 dropped_ranges;
    struct mutex lock;
    bool initialized;
};

int  ftl_trim_log_init(struct ftl_trim_log *log, u64 capacity);
void ftl_trim_log_cleanup(struct ftl_trim_log *log);
int  ftl_trim_log_append(struct ftl_trim_log *log, u64 start_lba, u64 count);
int  ftl_trim_log_snapshot(struct ftl_trim_log *log,
                           struct ftl_trim_range *out,
                           u64 out_capacity, u64 *count_out);

#endif /* __HFSSS_FTL_TRIM_LOG_H */
