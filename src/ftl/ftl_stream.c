#include "ftl/ftl_stream.h"

#include <string.h>

int ftl_stream_mgr_init(struct ftl_stream_mgr *mgr,
                        u32 max_open_host_streams)
{
    if (!mgr) {
        return HFSSS_ERR_INVAL;
    }

    memset(mgr, 0, sizeof(*mgr));
    if (max_open_host_streams == 0 ||
        max_open_host_streams > FTL_STREAM_HOST_COUNT) {
        max_open_host_streams = FTL_STREAM_HOST_COUNT;
    }

    for (u32 i = 0; i < FTL_STREAM_COUNT; i++) {
        mgr->streams[i].id = (enum ftl_stream_id)i;
    }
    mgr->max_open_host_streams = max_open_host_streams;
    mgr->initialized = true;
    return HFSSS_OK;
}

void ftl_stream_mgr_cleanup(struct ftl_stream_mgr *mgr)
{
    if (!mgr) {
        return;
    }
    memset(mgr, 0, sizeof(*mgr));
}

void ftl_stream_touch(struct ftl_stream_mgr *mgr, struct ftl_stream *stream)
{
    if (!mgr || !mgr->initialized || !stream) {
        return;
    }

    stream->last_used_tick = ++mgr->tick;
}

struct ftl_stream *ftl_stream_select_host_write(struct ftl_stream_mgr *mgr,
                                                u64 lba, bool had_old)
{
    struct ftl_stream *stream;

    if (!mgr || !mgr->initialized) {
        return NULL;
    }

    if (mgr->has_last_lba && lba == mgr->last_lba + 1) {
        mgr->sequential_run++;
    } else {
        mgr->sequential_run = 1;
    }
    mgr->last_lba = lba;
    mgr->has_last_lba = true;

    if (had_old) {
        stream = &mgr->streams[FTL_STREAM_HOT];
    } else if (mgr->sequential_run >= FTL_STREAM_SEQ_THRESHOLD) {
        stream = &mgr->streams[FTL_STREAM_SEQ];
    } else {
        stream = &mgr->streams[FTL_STREAM_DEFAULT];
    }

    ftl_stream_touch(mgr, stream);
    return stream;
}

struct ftl_stream *ftl_stream_select_gc(struct ftl_stream_mgr *mgr)
{
    if (!mgr || !mgr->initialized) {
        return NULL;
    }

    struct ftl_stream *stream = &mgr->streams[FTL_STREAM_GC];
    ftl_stream_touch(mgr, stream);
    return stream;
}

u32 ftl_stream_open_host_count(struct ftl_stream_mgr *mgr)
{
    u32 count = 0;

    if (!mgr || !mgr->initialized) {
        return 0;
    }

    for (u32 i = 0; i < FTL_STREAM_HOST_COUNT; i++) {
        if (mgr->streams[i].open_dsb) {
            count++;
        }
    }
    return count;
}

struct ftl_stream *ftl_stream_oldest_open_host_stream(
        struct ftl_stream_mgr *mgr, struct ftl_stream *exclude)
{
    struct ftl_stream *oldest = NULL;

    if (!mgr || !mgr->initialized) {
        return NULL;
    }

    for (u32 i = 0; i < FTL_STREAM_HOST_COUNT; i++) {
        struct ftl_stream *candidate = &mgr->streams[i];
        if (candidate == exclude || !candidate->open_dsb) {
            continue;
        }
        if (!oldest || candidate->last_used_tick < oldest->last_used_tick) {
            oldest = candidate;
        }
    }

    return oldest;
}
