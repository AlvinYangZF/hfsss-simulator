#include "ftl/ftl_debug.h"

#include <string.h>

#include "ftl/ftl_worker.h"

int ftl_debug_snapshot_mt(struct ftl_mt_ctx *ctx,
                          struct ftl_debug_snapshot *out)
{
    if (!ctx || !ctx->initialized || !out) {
        return HFSSS_ERR_INVAL;
    }

    memset(out, 0, sizeof(*out));
    out->mutation_worker_id = ctx->mutation_worker_id;
    out->read_worker_count = ctx->read_worker_count;
    out->open_host_streams = ftl_stream_open_host_count(&ctx->ftl.stream_mgr);

    mutex_lock(&ctx->ftl.map_log.lock, 0);
    out->map_log_records = ctx->ftl.map_log.count;
    out->map_log_lost_records = ctx->ftl.map_log.lost_count;
    mutex_unlock(&ctx->ftl.map_log.lock);

    mutex_lock(&ctx->ftl.trim_log.lock, 0);
    out->trim_log_ranges = ctx->ftl.trim_log.count;
    mutex_unlock(&ctx->ftl.trim_log.lock);
    return HFSSS_OK;
}
