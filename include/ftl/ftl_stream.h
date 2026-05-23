#ifndef __HFSSS_FTL_STREAM_H
#define __HFSSS_FTL_STREAM_H

#include "common/common.h"

struct ftl_data_superblock;

#define FTL_STREAM_SEQ_THRESHOLD 32

enum ftl_stream_id {
    FTL_STREAM_DEFAULT = 0,
    FTL_STREAM_SEQ = 1,
    FTL_STREAM_HOT = 2,
    FTL_STREAM_GC = 3,
    FTL_STREAM_COUNT = 4,
    FTL_STREAM_HOST_COUNT = 3,
};

struct ftl_stream {
    enum ftl_stream_id id;
    struct ftl_data_superblock *open_dsb;
    u64 last_used_tick;
};

struct ftl_stream_mgr {
    struct ftl_stream streams[FTL_STREAM_COUNT];
    u32 max_open_host_streams;
    u64 tick;
    u64 last_lba;
    u32 sequential_run;
    bool has_last_lba;
    bool initialized;
};

int  ftl_stream_mgr_init(struct ftl_stream_mgr *mgr,
                         u32 max_open_host_streams);
void ftl_stream_mgr_cleanup(struct ftl_stream_mgr *mgr);
struct ftl_stream *ftl_stream_select_host_write(struct ftl_stream_mgr *mgr,
                                                u64 lba, bool had_old);
struct ftl_stream *ftl_stream_select_gc(struct ftl_stream_mgr *mgr);
u32  ftl_stream_open_host_count(struct ftl_stream_mgr *mgr);
struct ftl_stream *ftl_stream_oldest_open_host_stream(
        struct ftl_stream_mgr *mgr, struct ftl_stream *exclude);
void ftl_stream_touch(struct ftl_stream_mgr *mgr, struct ftl_stream *stream);

#endif /* __HFSSS_FTL_STREAM_H */
