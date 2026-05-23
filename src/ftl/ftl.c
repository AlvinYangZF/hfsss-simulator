#include "ftl/ftl.h"
#include "ftl/ftl_backend_exec.h"
#include "ftl/io_queue.h"
#include "common/trace.h"
#include "common/io_err_trace.h"
#include "media/nand_profile.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Safety bounds for the dispatcher-driven retry loops in
 * ftl_{read,write}_page_mt_ex. The dispatcher signals on every die-ready
 * event so in low contention the loop exits after one or two iterations.
 * Under heavy contention (fio-012 bs=128k iodepth=16 type workloads)
 * the dispatcher may not be able to resolve all contention immediately;
 * the budget is sized to outlast worst-case scheduling jitter while
 * staying well below the NVMe 30s command timeout. Total worst-case wait =
 * RETRIES × WAIT_MS = 2048 × 10 ms ≈ 20 s upper bound (still inside the
 * NVMe 30 s timeout); under fio-012 stress the actual maximum retry
 * count observed is around 60-65, so the bulk of the budget is reserve.
 *
 * Historical note: the comment previously attributed the high retry
 * count to cmd_engine's pthread mutex unfairness. Both die_lock and
 * channel_lock were replaced with a FIFO-fair ticket lock (PR #119),
 * and the latency did not change — so pthread unfairness was not the
 * root cause. The retry budget remains as a bounded safety guard
 * for dispatcher / scheduling contention whose root cause is still
 * under investigation.
 */
#define FTL_DISPATCH_SAFETY_RETRIES   2048
#define FTL_DISPATCH_SAFETY_WAIT_MS   10
#define FTL_MAP_LOG_DEFAULT_CAPACITY   4096
#define FTL_TRIM_LOG_DEFAULT_CAPACITY  4096

/* Internal helper functions */
static int ftl_write_page(struct ftl_ctx *ctx, u64 lba, const void *data);
static int ftl_read_page(struct ftl_ctx *ctx, u64 lba, void *data);
static void ftl_decode_ppn(union ppn ppn, u32 *channel, u32 *chip, u32 *die, u32 *plane, u32 *block, u32 *page);
static void ftl_mark_ppn_invalid(struct ftl_ctx *ctx, union ppn ppn);
static int ftl_runtime_map_rebuild_from_legacy(struct ftl_ctx *ctx);
static void ftl_append_map_log(struct ftl_ctx *ctx, enum ftl_map_log_op op,
                               u64 lba, union ppn old_ppn,
                               union ppn new_ppn);
static int ftl_prepare_host_stream_open(struct ftl_ctx *ctx,
                                        struct ftl_stream *stream);
static void ftl_close_host_streams(struct ftl_ctx *ctx);
static enum ftl_backend_priority ftl_backend_prio_for_read(die_priority_t prio);
static enum ftl_backend_priority ftl_backend_prio_for_write(die_priority_t prio);
static bool ftl_dsb_contains_ppn(const struct ftl_data_superblock *dsb,
                                 union ppn ppn);
static int ftl_dsb_gc_run(struct ftl_ctx *ctx);

static void ftl_decode_ppn(union ppn ppn, u32 *channel, u32 *chip, u32 *die, u32 *plane, u32 *block, u32 *page)
{
    if (channel) *channel = ppn.bits.channel;
    if (chip) *chip = ppn.bits.chip;
    if (die) *die = ppn.bits.die;
    if (plane) *plane = ppn.bits.plane;
    if (block) *block = ppn.bits.block;
    if (page) *page = ppn.bits.page;
}

static void ftl_mark_ppn_invalid(struct ftl_ctx *ctx, union ppn ppn)
{
    u32 ch, chip, die, plane, block_id;
    int ret;

    if (!ctx) {
        return;
    }

    ret = dsb_mark_ppn_invalid(&ctx->dsb_mgr, ppn);
    if (ret == HFSSS_OK) {
        return;
    }

    ftl_decode_ppn(ppn, &ch, &chip, &die, &plane, &block_id, NULL);
    block_mark_page_invalid(&ctx->block_mgr, ch, chip, die, plane, block_id);
}

static int ftl_runtime_map_rebuild_from_legacy(struct ftl_ctx *ctx)
{
    if (!ctx || !ctx->runtime_map.initialized || !ctx->mapping.l2p_table) {
        return HFSSS_ERR_INVAL;
    }

    for (u64 lba = 0; lba < ctx->mapping.l2p_size; lba++) {
        if (!ctx->mapping.l2p_table[lba].valid) {
            continue;
        }
        int ret = ftl_map_update(&ctx->runtime_map, lba,
                                 ctx->mapping.l2p_table[lba].ppn, NULL);
        if (ret != HFSSS_OK) {
            return ret;
        }
    }

    return HFSSS_OK;
}

static void ftl_append_map_log(struct ftl_ctx *ctx, enum ftl_map_log_op op,
                               u64 lba, union ppn old_ppn,
                               union ppn new_ppn)
{
    if (!ctx || !ctx->map_log.initialized) {
        return;
    }

    (void)ftl_map_log_append(&ctx->map_log, op, lba, old_ppn, new_ppn, NULL);
}

static int ftl_prepare_host_stream_open(struct ftl_ctx *ctx,
                                        struct ftl_stream *stream)
{
    if (!ctx || !stream) {
        return HFSSS_ERR_INVAL;
    }

    if (stream->open_dsb) {
        return HFSSS_OK;
    }

    if (ftl_stream_open_host_count(&ctx->stream_mgr) <
        ctx->stream_mgr.max_open_host_streams) {
        return HFSSS_OK;
    }

    struct ftl_stream *victim =
        ftl_stream_oldest_open_host_stream(&ctx->stream_mgr, stream);
    if (!victim || !victim->open_dsb) {
        return HFSSS_OK;
    }

    int ret = dsb_close(&ctx->dsb_mgr, victim->open_dsb);
    if (ret != HFSSS_OK) {
        return ret;
    }
    victim->open_dsb = NULL;
    return HFSSS_OK;
}

static void ftl_close_host_streams(struct ftl_ctx *ctx)
{
    if (!ctx || !ctx->stream_mgr.initialized) {
        return;
    }

    for (u32 i = 0; i < FTL_STREAM_HOST_COUNT; i++) {
        struct ftl_stream *stream = &ctx->stream_mgr.streams[i];
        if (stream->open_dsb &&
            stream->open_dsb->state == FTL_DSB_OPEN) {
            dsb_close(&ctx->dsb_mgr, stream->open_dsb);
        }
        stream->open_dsb = NULL;
    }
    ctx->host_open_dsb = NULL;
}

static enum ftl_backend_priority ftl_backend_prio_for_read(die_priority_t prio)
{
    return prio == DIE_PRIO_HOST_READ ? FTL_BACKEND_HOST_READ
                                      : FTL_BACKEND_GC_RELOCATE_READ;
}

static enum ftl_backend_priority ftl_backend_prio_for_write(die_priority_t prio)
{
    return prio == DIE_PRIO_HOST_WRITE ? FTL_BACKEND_HOST_WRITE
                                       : FTL_BACKEND_GC_RELOCATE_WRITE;
}

static bool ftl_dsb_contains_ppn(const struct ftl_data_superblock *dsb,
                                 union ppn ppn)
{
    u32 i;

    if (!dsb) {
        return false;
    }

    for (i = 0; i < dsb->member_count; i++) {
        const struct ftl_dsb_member *member = &dsb->members[i];
        if (!member->active || !member->block) {
            continue;
        }
        if (member->channel == ppn.bits.channel &&
            member->chip == ppn.bits.chip &&
            member->die == ppn.bits.die &&
            member->plane == ppn.bits.plane &&
            member->block->block_id == ppn.bits.block) {
            return true;
        }
    }

    return false;
}

static int ftl_write_page(struct ftl_ctx *ctx, u64 lba, const void *data)
{
    struct ftl_dsb_write_target target;
    struct ftl_stream *stream;
    union ppn ppn;
    union ppn old_ppn;
    bool had_old;
    u32 phys_ch;
    u32 phys_chip;
    u32 phys_die;
    u32 phys_plane;
    int ret;
    int write_retry;
    const int max_write_retries = 3;
    u8 *verify_buf = NULL;

    old_ppn.raw = 0;
    had_old = mapping_l2p(&ctx->mapping, lba, &old_ppn) == HFSSS_OK;

    stream = ftl_stream_select_host_write(&ctx->stream_mgr, lba, had_old);
    if (!stream) {
        return HFSSS_ERR_INVAL;
    }
    ret = ftl_prepare_host_stream_open(ctx, stream);
    if (ret != HFSSS_OK) {
        return ret;
    }

    ret = dsb_reserve_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
    if (ret == HFSSS_ERR_NOSPC) {
        ftl_gc_trigger(ctx, GC_TRIGGER_HOST_WRITE);
        ret = dsb_reserve_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
    }
    if (ret != HFSSS_OK) {
        return ret;
    }
    ctx->host_open_dsb = stream->open_dsb;

    phys_ch    = target.block->channel;
    phys_chip  = target.block->chip;
    phys_die   = target.block->die;
    phys_plane = target.block->plane;
    ppn = target.ppn;

    /* Write with retry logic */
    for (write_retry = 0; write_retry < max_write_retries; write_retry++) {
        /* Write through HAL */
        ret = hal_nand_program_sync(ctx->hal, phys_ch, phys_chip, phys_die, phys_plane,
                                     target.block->block_id, target.page, data, NULL);

        if (ret != HFSSS_OK) {
            ctx->error.write_error_count++;
            continue;
        }

        /* Write Verify - read back and verify */
        error_write_verify_attempt(&ctx->error);
        verify_buf = (u8 *)malloc(ctx->config.page_size);
        if (verify_buf) {
            ret = hal_nand_read_sync(ctx->hal, phys_ch, phys_chip, phys_die, phys_plane,
                                      target.block->block_id, target.page, verify_buf, NULL);
            if (ret == HFSSS_OK && memcmp(data, verify_buf, ctx->config.page_size) == 0) {
                free(verify_buf);
                verify_buf = NULL;
                break; /* Verify passed */
            }

            /* Verify failed */
            error_write_verify_failure(&ctx->error);
            free(verify_buf);
            verify_buf = NULL;
        }
    }

    if (ret != HFSSS_OK) {
        if (target.block) {
            if (ret == HFSSS_ERR_IO) {
                block_mark_bad(&ctx->block_mgr, target.block);
            } else {
                block_mark_closed(&ctx->block_mgr, target.block);
            }
        }
        dsb_cancel_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
        ctx->host_open_dsb = stream->open_dsb;
        return ret;
    }

    ret = dsb_account_write(&ctx->dsb_mgr, &target);
    if (ret != HFSSS_OK) {
        dsb_cancel_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
        ctx->host_open_dsb = stream->open_dsb;
        return ret;
    }

    /* Update runtime and legacy L2P mapping after DSB accounting is visible. */
    ret = ftl_map_update(&ctx->runtime_map, lba, ppn, &old_ppn);
    if (ret != HFSSS_OK) {
        dsb_cancel_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
        ctx->host_open_dsb = stream->open_dsb;
        return ret;
    }

    ret = mapping_update(&ctx->mapping, lba, ppn, NULL);
    if (ret != HFSSS_OK) {
        if (had_old) {
            (void)ftl_map_update(&ctx->runtime_map, lba, old_ppn, NULL);
        } else {
            (void)ftl_map_trim(&ctx->runtime_map, lba, NULL);
        }
        dsb_cancel_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
        ctx->host_open_dsb = stream->open_dsb;
        return ret;
    }

    ret = dsb_publish_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
    if (ret != HFSSS_OK) {
        return ret;
    }
    ctx->host_open_dsb = stream->open_dsb;

    if (had_old) {
        ftl_mark_ppn_invalid(ctx, old_ppn);
    }

    /* Append write operation to superblock journal */
    sb_journal_append(&ctx->sb, JRNL_OP_WRITE, lba, ppn.raw);
    ftl_append_map_log(ctx, FTL_MAP_LOG_WRITE, lba, old_ppn, ppn);

    /* Track host write pages for WAF */
    ctx->stats.host_write_pages++;

    /* Check if GC should be triggered */
    u64 free_blocks = block_get_free_count(&ctx->block_mgr);
    if (gc_should_trigger(&ctx->gc, free_blocks)) {
        /*
         * Free-block watermark crossed during a host write. Tag the
         * pass as FREE_SB_LOW so the dispatcher can pre-empt host IO
         * if free blocks are critically scarce.
         */
        ftl_gc_trigger(ctx, GC_TRIGGER_FREE_SB_LOW);
    }

    return HFSSS_OK;
}

static int ftl_read_page(struct ftl_ctx *ctx, u64 lba, void *data)
{
    union ppn ppn;
    u32 ch, chip, die, plane, block, page;
    int ret;
    int retry_count;
    const int max_retries = READ_RETRY_MAX_ATTEMPTS;

    /* Look up L2P mapping */
    ret = mapping_l2p(&ctx->mapping, lba, &ppn);
    if (ret != HFSSS_OK) {
        return ret;
    }

    /* Decode PPN */
    ftl_decode_ppn(ppn, &ch, &chip, &die, &plane, &block, &page);

    /* Try reading with different voltage offsets */
    for (retry_count = 0; retry_count < max_retries; retry_count++) {
        /* Read through HAL - for retry, use voltage offset */
        ret = hal_nand_read_sync(ctx->hal, ch, chip, die, plane, block, page, data, NULL);

        if (ret == HFSSS_OK) {
            /* If it's a retry that succeeded, track statistics */
            if (retry_count > 0) {
                error_read_retry_success(&ctx->error);
            }
            return HFSSS_OK;
        }

        /* Track retry attempt */
        if (retry_count > 0) {
            error_read_retry_attempt(&ctx->error);
        }
    }

    /* All retry attempts failed */
    ctx->error.uncorrectable_count++;
    return ret;
}

int ftl_init(struct ftl_ctx *ctx, struct ftl_config *config, struct hal_ctx *hal)
{
    u32 cwb_count;
    u64 l2p_size;
    u64 p2l_size;
    u64 total_blocks;
    u32 op_blocks;
    u32 user_blocks;
    int ret;

    if (!ctx || !config || !hal) {
        return HFSSS_ERR_INVAL;
    }

    memset(ctx, 0, sizeof(*ctx));

    /* Copy config */
    memcpy(&ctx->config, config, sizeof(*config));
    ctx->hal = hal;
    /*
     * Resolve the active NAND profile once at init. FTL does not hold
     * a mutable profile reference — a profile switch would require
     * tearing down the FTL stack (mapping, CWB, block manager are all
     * keyed off profile-derived geometry/capability in later phases).
     * Safe to be NULL: query helpers fall back to legacy defaults.
     */
    ctx->profile = hal_get_profile(hal);

    /* Initialize lock */
    ret = mutex_init(&ctx->lock);
    if (ret != HFSSS_OK) {
        return ret;
    }

    /* Calculate CWB count */
    cwb_count = config->channel_count * config->planes_per_die;
    ctx->cwb_count = cwb_count;

    /* Allocate CWB array */
    ctx->cwbs = (struct cwb *)calloc(cwb_count, sizeof(struct cwb));
    if (!ctx->cwbs) {
        mutex_cleanup(&ctx->lock);
        return HFSSS_ERR_NOMEM;
    }
    /* Per-CWB mutex guards the write path against concurrent callers. */
    for (u32 i = 0; i < cwb_count; i++) {
        pthread_mutex_init(&ctx->cwbs[i].lock, NULL);
    }

    /* Calculate L2P/P2L sizes */
    l2p_size = config->total_lbas;
    p2l_size = (u64)config->channel_count * config->chips_per_channel *
                config->dies_per_chip * config->planes_per_die *
                config->blocks_per_plane * config->pages_per_block;

    /* Initialize mapping */
    ret = mapping_init(&ctx->mapping, l2p_size, p2l_size);
    if (ret != HFSSS_OK) {
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    ret = ftl_map_init(&ctx->runtime_map, l2p_size);
    if (ret != HFSSS_OK) {
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    ret = ftl_map_log_init(&ctx->map_log, FTL_MAP_LOG_DEFAULT_CAPACITY);
    if (ret != HFSSS_OK) {
        ftl_map_cleanup(&ctx->runtime_map);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    ret = ftl_trim_log_init(&ctx->trim_log, FTL_TRIM_LOG_DEFAULT_CAPACITY);
    if (ret != HFSSS_OK) {
        ftl_map_log_cleanup(&ctx->map_log);
        ftl_map_cleanup(&ctx->runtime_map);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    ret = ftl_stream_mgr_init(&ctx->stream_mgr, FTL_STREAM_HOST_COUNT);
    if (ret != HFSSS_OK) {
        ftl_trim_log_cleanup(&ctx->trim_log);
        ftl_map_log_cleanup(&ctx->map_log);
        ftl_map_cleanup(&ctx->runtime_map);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    /* Calculate over-provisioned blocks */
    total_blocks = (u64)config->channel_count * config->chips_per_channel *
                   config->dies_per_chip * config->planes_per_die *
                   config->blocks_per_plane;
    user_blocks = total_blocks * (100 - config->op_ratio) / 100;
    op_blocks = total_blocks - user_blocks;
    (void)user_blocks;
    (void)op_blocks;

    /* Initialize block manager */
    ret = block_mgr_init(&ctx->block_mgr, config->channel_count, config->chips_per_channel,
                         config->dies_per_chip, config->planes_per_die, config->blocks_per_plane);
    if (ret != HFSSS_OK) {
        ftl_map_cleanup(&ctx->runtime_map);
        ftl_map_log_cleanup(&ctx->map_log);
        ftl_trim_log_cleanup(&ctx->trim_log);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    /* Pre-scan for factory-bad blocks and retire them before first allocation. */
    {
        u32 ch, chip, die, plane, blk;
        for (ch = 0; ch < config->channel_count; ch++) {
            for (chip = 0; chip < config->chips_per_channel; chip++) {
                for (die = 0; die < config->dies_per_chip; die++) {
                    for (plane = 0; plane < config->planes_per_die; plane++) {
                        for (blk = 0; blk < config->blocks_per_plane; blk++) {
                            if (hal_ctx_nand_is_bad_block(hal, ch, chip, die, plane, blk) == 1) {
                                struct block_desc *bd = block_find_by_coords(
                                        &ctx->block_mgr, ch, chip, die, plane, blk);
                                if (bd) {
                                    block_mark_bad(&ctx->block_mgr, bd);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    /* Initialize superblock metadata subsystem */
    ret = sb_init(&ctx->sb, &ctx->block_mgr, hal, config);
    if (ret != HFSSS_OK) {
        block_mgr_cleanup(&ctx->block_mgr);
        ftl_trim_log_cleanup(&ctx->trim_log);
        ftl_map_log_cleanup(&ctx->map_log);
        ftl_map_cleanup(&ctx->runtime_map);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    ret = backend_sched_init(&ctx->backend_sched, config);
    if (ret != HFSSS_OK) {
        sb_cleanup(&ctx->sb);
        block_mgr_cleanup(&ctx->block_mgr);
        ftl_trim_log_cleanup(&ctx->trim_log);
        ftl_map_log_cleanup(&ctx->map_log);
        ftl_map_cleanup(&ctx->runtime_map);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    ret = dsb_mgr_init(&ctx->dsb_mgr, config, &ctx->block_mgr);
    if (ret != HFSSS_OK) {
        backend_sched_cleanup(&ctx->backend_sched);
        sb_cleanup(&ctx->sb);
        block_mgr_cleanup(&ctx->block_mgr);
        ftl_trim_log_cleanup(&ctx->trim_log);
        ftl_map_log_cleanup(&ctx->map_log);
        ftl_map_cleanup(&ctx->runtime_map);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }
    ctx->dsb_mgr.backend_sched = &ctx->backend_sched;

    /* Recover mapping and DSB metadata from superblock if a checkpoint exists. */
    if (sb_has_valid_checkpoint(&ctx->sb)) {
        ret = sb_recover_ex(&ctx->sb, &ctx->mapping, &ctx->block_mgr,
                            &ctx->dsb_mgr);
        if (ret != HFSSS_OK) {
            dsb_mgr_cleanup(&ctx->dsb_mgr);
            backend_sched_cleanup(&ctx->backend_sched);
            sb_cleanup(&ctx->sb);
            block_mgr_cleanup(&ctx->block_mgr);
            ftl_trim_log_cleanup(&ctx->trim_log);
            ftl_map_log_cleanup(&ctx->map_log);
            ftl_map_cleanup(&ctx->runtime_map);
            mapping_cleanup(&ctx->mapping);
            free(ctx->cwbs);
            mutex_cleanup(&ctx->lock);
            return ret;
        }
        ctx->host_open_dsb = ctx->dsb_mgr.open_list;
        ctx->stream_mgr.streams[FTL_STREAM_DEFAULT].open_dsb =
            ctx->host_open_dsb;
        ret = ftl_runtime_map_rebuild_from_legacy(ctx);
        if (ret != HFSSS_OK) {
            dsb_mgr_cleanup(&ctx->dsb_mgr);
            backend_sched_cleanup(&ctx->backend_sched);
            sb_cleanup(&ctx->sb);
            block_mgr_cleanup(&ctx->block_mgr);
            ftl_trim_log_cleanup(&ctx->trim_log);
            ftl_map_log_cleanup(&ctx->map_log);
            ftl_map_cleanup(&ctx->runtime_map);
            mapping_cleanup(&ctx->mapping);
            free(ctx->cwbs);
            mutex_cleanup(&ctx->lock);
            return ret;
        }
    }

    /* Initialize GC */
    ret = gc_init(&ctx->gc, config->gc_policy, config->gc_threshold,
                  config->gc_hiwater, config->gc_lowater);
    if (ret != HFSSS_OK) {
        dsb_mgr_cleanup(&ctx->dsb_mgr);
        backend_sched_cleanup(&ctx->backend_sched);
        sb_cleanup(&ctx->sb);
        block_mgr_cleanup(&ctx->block_mgr);
        ftl_trim_log_cleanup(&ctx->trim_log);
        ftl_map_log_cleanup(&ctx->map_log);
        ftl_map_cleanup(&ctx->runtime_map);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }
    gc_attach_dsb(&ctx->gc, &ctx->dsb_mgr, &ctx->gc_open_dsb);
    gc_attach_runtime_map(&ctx->gc, &ctx->runtime_map);
    gc_attach_map_log(&ctx->gc, &ctx->map_log);

    /* Initialize other components */
    ret = wear_level_init(&ctx->wl);
    if (ret != HFSSS_OK) {
        gc_cleanup(&ctx->gc);
        dsb_mgr_cleanup(&ctx->dsb_mgr);
        backend_sched_cleanup(&ctx->backend_sched);
        sb_cleanup(&ctx->sb);
        block_mgr_cleanup(&ctx->block_mgr);
        ftl_trim_log_cleanup(&ctx->trim_log);
        ftl_map_log_cleanup(&ctx->map_log);
        ftl_map_cleanup(&ctx->runtime_map);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    ret = ecc_init(&ctx->ecc, ECC_BCH);
    if (ret != HFSSS_OK) {
        wear_level_cleanup(&ctx->wl);
        gc_cleanup(&ctx->gc);
        dsb_mgr_cleanup(&ctx->dsb_mgr);
        backend_sched_cleanup(&ctx->backend_sched);
        sb_cleanup(&ctx->sb);
        block_mgr_cleanup(&ctx->block_mgr);
        ftl_trim_log_cleanup(&ctx->trim_log);
        ftl_map_log_cleanup(&ctx->map_log);
        ftl_map_cleanup(&ctx->runtime_map);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    ret = error_init(&ctx->error);
    if (ret != HFSSS_OK) {
        ecc_cleanup(&ctx->ecc);
        wear_level_cleanup(&ctx->wl);
        gc_cleanup(&ctx->gc);
        dsb_mgr_cleanup(&ctx->dsb_mgr);
        backend_sched_cleanup(&ctx->backend_sched);
        sb_cleanup(&ctx->sb);
        block_mgr_cleanup(&ctx->block_mgr);
        ftl_trim_log_cleanup(&ctx->trim_log);
        ftl_map_log_cleanup(&ctx->map_log);
        ftl_map_cleanup(&ctx->runtime_map);
        mapping_cleanup(&ctx->mapping);
        free(ctx->cwbs);
        mutex_cleanup(&ctx->lock);
        return ret;
    }

    /*
     * Install the per-die wait-queue dispatcher only after every fallible
     * FTL subcomponent has initialized successfully. That keeps failed
     * ftl_init attempts from leaving a notifier hook on the shared
     * nand_device. Tolerated NULL: tests that init FTL without a
     * fully-wired media stack run with the dispatcher disabled and fall
     * back to the safety retry budget alone.
     */
    ctx->die_disp = die_dispatcher_create(hal_get_nand_device(hal));

    ctx->initialized = true;
    return HFSSS_OK;
}

void ftl_cleanup(struct ftl_ctx *ctx)
{
    if (!ctx) {
        return;
    }

    mutex_lock(&ctx->lock, 0);

    error_cleanup(&ctx->error);
    ecc_cleanup(&ctx->ecc);
    wear_level_cleanup(&ctx->wl);
    gc_flush_dst(&ctx->gc, &ctx->block_mgr);
    gc_cleanup(&ctx->gc);
    dsb_mgr_cleanup(&ctx->dsb_mgr);
    backend_sched_cleanup(&ctx->backend_sched);
    sb_cleanup(&ctx->sb);
    block_mgr_cleanup(&ctx->block_mgr);
    ftl_stream_mgr_cleanup(&ctx->stream_mgr);
    ftl_trim_log_cleanup(&ctx->trim_log);
    ftl_map_log_cleanup(&ctx->map_log);
    ftl_map_cleanup(&ctx->runtime_map);
    mapping_cleanup(&ctx->mapping);
    for (u32 i = 0; i < ctx->cwb_count; i++) {
        pthread_mutex_destroy(&ctx->cwbs[i].lock);
    }
    free(ctx->cwbs);

    ctx->initialized = false;

    mutex_unlock(&ctx->lock);
    mutex_cleanup(&ctx->lock);

    /*
     * Tear down the dispatcher AFTER the FTL lock is released so any
     * residual notifier in flight from cmd_engine has nothing left to
     * mutate; the dispatcher's destroy walks every queue and signals
     * shutdown to any straggler waiters before freeing.
     */
    die_dispatcher_destroy(ctx->die_disp);
    ctx->die_disp = NULL;

    memset(ctx, 0, sizeof(*ctx));
}

int ftl_read(struct ftl_ctx *ctx, u64 lba, u32 len, void *data)
{
    u64 pages;
    u64 i;
    u8 *ptr;
    int ret;

    if (!ctx || !ctx->initialized || !data) {
        return HFSSS_ERR_INVAL;
    }

    /* Calculate number of pages */
    pages = (len + ctx->config.page_size - 1) / ctx->config.page_size;

    mutex_lock(&ctx->lock, 0);

    /* Read each page */
    ptr = (u8 *)data;
    for (i = 0; i < pages; i++) {
        ret = ftl_read_page(ctx, lba + i, ptr);
        if (ret != HFSSS_OK) {
            mutex_unlock(&ctx->lock);
            return ret;
        }
        ptr += ctx->config.page_size;
    }

    /* Update stats */
    ctx->stats.read_count++;
    ctx->stats.read_bytes += len;

    mutex_unlock(&ctx->lock);

    return HFSSS_OK;
}

int ftl_write(struct ftl_ctx *ctx, u64 lba, u32 len, const void *data)
{
    u64 pages;
    u64 i;
    const u8 *ptr;
    int ret;

    if (!ctx || !ctx->initialized || !data) {
        return HFSSS_ERR_INVAL;
    }

    /* Calculate number of pages */
    pages = (len + ctx->config.page_size - 1) / ctx->config.page_size;
    if (pages > 0 &&
        (lba >= ctx->config.total_lbas ||
         pages > ctx->config.total_lbas - lba)) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&ctx->lock, 0);

    /* Write each page */
    ptr = (const u8 *)data;
    for (i = 0; i < pages; i++) {
        ret = ftl_write_page(ctx, lba + i, ptr);
        if (ret != HFSSS_OK) {
            mutex_unlock(&ctx->lock);
            return ret;
        }
        ptr += ctx->config.page_size;
    }

    /* Update stats */
    ctx->stats.write_count++;
    ctx->stats.write_bytes += len;

    mutex_unlock(&ctx->lock);

    return HFSSS_OK;
}

int ftl_trim(struct ftl_ctx *ctx, u64 lba, u32 len)
{
    u64 pages;
    u64 i;
    int ret;

    if (!ctx || !ctx->initialized) {
        return HFSSS_ERR_INVAL;
    }

    /* Calculate number of pages */
    pages = (len + ctx->config.page_size - 1) / ctx->config.page_size;

    mutex_lock(&ctx->lock, 0);
    (void)ftl_trim_log_append(&ctx->trim_log, lba, pages);

    /* Unmap each page, marking the superseded physical page as invalid
     * so GC victim selection has accurate invalid-page counts. */
    for (i = 0; i < pages; i++) {
        union ppn ppn;
        union ppn zero;
        bool had_mapping = false;
        zero.raw = 0;
        if (mapping_l2p(&ctx->mapping, lba + i, &ppn) == HFSSS_OK) {
            ftl_mark_ppn_invalid(ctx, ppn);
            had_mapping = true;
        }
        (void)ftl_map_trim(&ctx->runtime_map, lba + i, NULL);
        ret = mapping_remove(&ctx->mapping, lba + i);
        if (had_mapping) {
            ftl_append_map_log(ctx, FTL_MAP_LOG_TRIM, lba + i, ppn, zero);
        }
        /* Ignore error - page may not be mapped */
        (void)ret;
    }

    if (pages == 1) {
        sb_journal_append(&ctx->sb, JRNL_OP_TRIM, lba, 0);
    } else if (pages > 1) {
        sb_journal_append_range(&ctx->sb, JRNL_OP_TRIM_RANGE, lba, 0, pages, 0);
    }

    /* Update stats */
    ctx->stats.trim_count++;

    mutex_unlock(&ctx->lock);

    return HFSSS_OK;
}

int ftl_flush(struct ftl_ctx *ctx)
{
    u32 i;

    if (!ctx || !ctx->initialized) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&ctx->lock, 0);

    /* Close all open CWB blocks */
    for (i = 0; i < ctx->cwb_count; i++) {
        struct cwb *cwb = &ctx->cwbs[i];
        if (cwb->block && cwb->block->state == FTL_BLOCK_OPEN) {
            block_mark_closed(&ctx->block_mgr, cwb->block);
            cwb->block = NULL;
            cwb->current_page = 0;
        }
    }

    ftl_close_host_streams(ctx);
    if (ctx->gc_open_dsb && ctx->gc_open_dsb->state == FTL_DSB_OPEN) {
        dsb_close(&ctx->dsb_mgr, ctx->gc_open_dsb);
        ctx->gc_open_dsb = NULL;
    }

    /* Close the persistent GC destination block if open. */
    gc_flush_dst(&ctx->gc, &ctx->block_mgr);

    /* Flush journal buffer and write checkpoint to superblock */
    sb_journal_flush(&ctx->sb);
    sb_checkpoint_write_ex(&ctx->sb, &ctx->mapping, &ctx->dsb_mgr);

    mutex_unlock(&ctx->lock);

    return HFSSS_OK;
}

void ftl_get_stats(struct ftl_ctx *ctx, struct ftl_stats *stats)
{
    if (!ctx || !stats) {
        return;
    }

    mutex_lock(&ctx->lock, 0);

    memcpy(stats, &ctx->stats, sizeof(*stats));

    /* Add GC stats */
    u64 gc_count, moved_pages, reclaimed_blocks, gc_write_pages;
    gc_get_stats(&ctx->gc, &gc_count, &moved_pages, &reclaimed_blocks, &gc_write_pages);
    stats->gc_count = gc_count;
    stats->moved_pages = moved_pages;
    stats->reclaimed_blocks = reclaimed_blocks;
    stats->gc_write_pages = gc_write_pages;

    /* Calculate Write Amplification Factor (WAF) */
    if (stats->host_write_pages > 0) {
        stats->waf = (double)(stats->host_write_pages + stats->gc_write_pages) / stats->host_write_pages;
    } else {
        stats->waf = 0.0;
    }

    mutex_unlock(&ctx->lock);
}

void ftl_reset_stats(struct ftl_ctx *ctx)
{
    if (!ctx) {
        return;
    }

    mutex_lock(&ctx->lock, 0);

    memset(&ctx->stats, 0, sizeof(ctx->stats));

    mutex_unlock(&ctx->lock);
}

int ftl_map_l2p(struct ftl_ctx *ctx, u64 lba, union ppn *ppn)
{
    if (!ctx || !ppn) {
        return HFSSS_ERR_INVAL;
    }

    return mapping_l2p(&ctx->mapping, lba, ppn);
}

int ftl_unmap_lba(struct ftl_ctx *ctx, u64 lba)
{
    if (!ctx) {
        return HFSSS_ERR_INVAL;
    }

    return mapping_remove(&ctx->mapping, lba);
}

int ftl_checkpoint(struct ftl_ctx *ctx)
{
    if (!ctx || !ctx->initialized) {
        return HFSSS_ERR_INVAL;
    }
    sb_journal_flush(&ctx->sb);
    return sb_checkpoint_write_ex(&ctx->sb, &ctx->mapping, &ctx->dsb_mgr);
}

static int ftl_dsb_gc_run(struct ftl_ctx *ctx)
{
    struct ftl_data_superblock *victim;
    u8 *page_buf = NULL;
    u64 moved = 0;
    u64 reclaimed = 0;
    int ret = HFSSS_OK;

    if (!ctx || !ctx->initialized) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&ctx->gc.lock, 0);
    if (ctx->gc.running) {
        mutex_unlock(&ctx->gc.lock);
        return HFSSS_ERR_BUSY;
    }
    ctx->gc.running = true;
    mutex_unlock(&ctx->gc.lock);

    victim = dsb_find_victim(&ctx->dsb_mgr, ctx->gc.policy);
    if (!victim) {
        ret = HFSSS_ERR_NOENT;
        goto out_stats;
    }

    ret = dsb_mark_gc(&ctx->dsb_mgr, victim);
    if (ret != HFSSS_OK) {
        goto out_stats;
    }

    if (ctx->hal && ctx->hal->nand) {
        u32 page_size = ctx->hal->nand->page_size;

        page_buf = (u8 *)malloc(page_size);
        if (!page_buf) {
            dsb_unmark_gc(&ctx->dsb_mgr, victim);
            ret = HFSSS_ERR_NOMEM;
            goto out_stats;
        }

        for (u64 lba = 0; lba < ctx->mapping.l2p_size; lba++) {
            struct ftl_dsb_write_target target;
            union ppn src_ppn;
            u8 spare_buf[64];

            if (mapping_l2p(&ctx->mapping, lba, &src_ppn) != HFSSS_OK) {
                continue;
            }
            if (!ftl_dsb_contains_ppn(victim, src_ppn)) {
                continue;
            }

            memset(spare_buf, 0xFF, sizeof(spare_buf));
            ret = hal_nand_read_sync(ctx->hal,
                                     src_ppn.bits.channel,
                                     src_ppn.bits.chip,
                                     src_ppn.bits.die,
                                     src_ppn.bits.plane,
                                     src_ppn.bits.block,
                                     src_ppn.bits.page,
                                     page_buf, spare_buf);
            if (ret != HFSSS_OK) {
                mapping_remove(&ctx->mapping, lba);
                dsb_mark_ppn_invalid(&ctx->dsb_mgr, src_ppn);
                continue;
            }

            ret = dsb_reserve_write(&ctx->dsb_mgr, &ctx->gc_open_dsb,
                                    &target);
            if (ret != HFSSS_OK) {
                free(page_buf);
                dsb_unmark_gc(&ctx->dsb_mgr, victim);
                goto out_stats;
            }

            ret = hal_nand_program_sync(ctx->hal,
                                        target.ppn.bits.channel,
                                        target.ppn.bits.chip,
                                        target.ppn.bits.die,
                                        target.ppn.bits.plane,
                                        target.ppn.bits.block,
                                        target.ppn.bits.page,
                                        page_buf, spare_buf);
            if (ret != HFSSS_OK) {
                if (ret == HFSSS_ERR_IO) {
                    block_mark_bad(&ctx->block_mgr, target.block);
                } else {
                    block_mark_closed(&ctx->block_mgr, target.block);
                }
                dsb_cancel_write(&ctx->dsb_mgr, &ctx->gc_open_dsb, &target);
                mapping_remove(&ctx->mapping, lba);
                dsb_mark_ppn_invalid(&ctx->dsb_mgr, src_ppn);
                continue;
            }

            ret = dsb_account_write(&ctx->dsb_mgr, &target);
            if (ret != HFSSS_OK) {
                dsb_cancel_write(&ctx->dsb_mgr, &ctx->gc_open_dsb, &target);
                free(page_buf);
                dsb_unmark_gc(&ctx->dsb_mgr, victim);
                goto out_stats;
            }

            ret = mapping_update(&ctx->mapping, lba, target.ppn, NULL);
            if (ret != HFSSS_OK) {
                dsb_cancel_write(&ctx->dsb_mgr, &ctx->gc_open_dsb, &target);
                free(page_buf);
                dsb_unmark_gc(&ctx->dsb_mgr, victim);
                goto out_stats;
            }

            ret = dsb_publish_write(&ctx->dsb_mgr, &ctx->gc_open_dsb,
                                    &target);
            if (ret != HFSSS_OK) {
                free(page_buf);
                dsb_unmark_gc(&ctx->dsb_mgr, victim);
                goto out_stats;
            }
            dsb_mark_ppn_invalid(&ctx->dsb_mgr, src_ppn);
            moved++;
        }

        free(page_buf);
    }

    if (ctx->hal) {
        for (u32 i = 0; i < victim->member_count; i++) {
            struct ftl_dsb_member *member = &victim->members[i];

            if (!member->active || !member->block) {
                continue;
            }

            ret = hal_nand_erase_sync(ctx->hal,
                                      member->channel,
                                      member->chip,
                                      member->die,
                                      member->plane,
                                      member->block->block_id);
            if (ret != HFSSS_OK) {
                block_mark_bad(&ctx->block_mgr, member->block);
                continue;
            }
            reclaimed++;
        }
    }

    ret = dsb_free(&ctx->dsb_mgr, victim);

out_stats:
    mutex_lock(&ctx->gc.lock, 0);
    if (ret == HFSSS_OK || moved > 0 || reclaimed > 0) {
        ctx->gc.gc_count++;
        ctx->gc.moved_pages += moved;
        ctx->gc.reclaimed_blocks += reclaimed;
        ctx->gc.gc_write_pages += moved;
    }
    ctx->gc.running = false;
    mutex_unlock(&ctx->gc.lock);

    return ret;
}

int ftl_gc_trigger(struct ftl_ctx *ctx, gc_trigger_t trigger)
{
    if (!ctx || !ctx->initialized) {
        return HFSSS_ERR_INVAL;
    }

    gc_set_trigger(&ctx->gc, trigger);
    if (ctx->dsb_mgr.enabled) {
        return ftl_dsb_gc_run(ctx);
    }
    return gc_run(&ctx->gc, &ctx->block_mgr, &ctx->mapping, ctx->hal);
}

/* ===================================================================
 * Multi-threaded page operations — use TAA shards instead of global lock.
 * These are called by FTL worker threads; they must NOT hold ctx->lock.
 * The block_mgr has its own internal mutex for allocation safety.
 * =================================================================== */

#include "ftl/taa.h"

int ftl_read_page_mt_ex(struct ftl_ctx *ctx, struct taa_ctx *taa,
                        u64 lba, void *data, die_priority_t prio)
{
    union ppn ppn;
    u32 ch, chip, die;
    int ret;
    int retry_count;

    if (!ctx || !taa || !data) {
        return HFSSS_ERR_INVAL;
    }

    /* Runtime map is the MT read source; TAA fallback keeps older tests
     * that seed TAA directly working during the transition. */
    ret = ftl_map_lookup(&ctx->runtime_map, lba, &ppn);
    if (ret != HFSSS_OK) {
        ret = taa_lookup(taa, lba, &ppn);
    }
    if (ret != HFSSS_OK) {
        return ret;
    }

#ifdef HFSSS_DEBUG_TRACE
    TRACE_EMIT(TRACE_POINT_T3_PPN_DONE, (uint32_t)IO_OP_READ, lba,
               (uint64_t)ppn.raw, 0, 0);
#endif

    /* Decode PPN */
    ftl_decode_ppn(ppn, &ch, &chip, &die, NULL, NULL, NULL);

    /*
     * Submit + dispatcher-driven wait on transient die-busy. The loop
     * normally exits in one or two iterations: cmd_engine returns
     * HFSSS_OK on the first try when the target die is idle, or it
     * returns HFSSS_ERR_BUSY and we block on die_dispatcher_wait until
     * the next die-ready event. The safety budget bounds total worst-
     * case wait if the dispatcher is unavailable (NULL hal/dev path
     * during early test setup) or misbehaving.
     */
    for (retry_count = 0; retry_count < FTL_DISPATCH_SAFETY_RETRIES; retry_count++) {
#ifdef HFSSS_DEBUG_TRACE
        TRACE_EMIT(TRACE_POINT_T4_PRE_HAL, (uint32_t)IO_OP_READ, lba,
                   (uint64_t)ppn.raw, 0, 0);
#endif
        ret = ftl_backend_submit_read(ctx, ppn, data, NULL,
                                      ftl_backend_prio_for_read(prio));

        if (ret == HFSSS_OK) {
            if (retry_count > 0) {
                error_read_retry_success(&ctx->error);
            }
            return HFSSS_OK;
        }

        if (retry_count > 0) {
            error_read_retry_attempt(&ctx->error);
        }
        IO_ERR_TRACE("L=ftl_read_page_mt site=hal-read-retry lba=%llu ppn=0x%016llx retry=%d/%d rc=%d",
                     (unsigned long long)lba, (unsigned long long)ppn.raw,
                     retry_count, FTL_DISPATCH_SAFETY_RETRIES, ret);
        if (ret != HFSSS_ERR_BUSY && ret != HFSSS_ERR_AGAIN) {
            continue;
        }
        if (ctx->die_disp) {
            int rc_wait = die_dispatcher_wait(ctx->die_disp, ch, chip, die,
                                              prio, FTL_DISPATCH_SAFETY_WAIT_MS);
            if (rc_wait == HFSSS_ERR_SHUTDOWN) {
                return HFSSS_ERR_SHUTDOWN;
            }
            /* On ETIMEDOUT or 0 (signaled), fall through to the next
             * iteration; the loop's safety budget bounds total wait. */
        }
    }

    /* All retry attempts failed */
    IO_ERR_TRACE("L=ftl_read_page_mt site=hal-read-final lba=%llu ppn=0x%016llx rc=%d",
                 (unsigned long long)lba, (unsigned long long)ppn.raw, ret);
    ctx->error.uncorrectable_count++;
    return ret;
}

int ftl_read_page_mt(struct ftl_ctx *ctx, struct taa_ctx *taa,
                     u64 lba, void *data)
{
    return ftl_read_page_mt_ex(ctx, taa, lba, data, DIE_PRIO_HOST_READ);
}

int ftl_write_page_mt_ex(struct ftl_ctx *ctx, struct taa_ctx *taa,
                         u64 lba, const void *data, die_priority_t prio)
{
    struct ftl_dsb_write_target target;
    struct ftl_stream *stream;
    union ppn ppn;
    union ppn old_ppn;
    bool had_old;
    u32 phys_ch;
    u32 phys_chip;
    u32 phys_die;
    int ret;
    int write_retry;

    if (!ctx || !taa || !data) {
        IO_ERR_TRACE("L=ftl_write_page_mt site=bad-arg lba=%llu rc=%d",
                     (unsigned long long)lba, HFSSS_ERR_INVAL);
        return HFSSS_ERR_INVAL;
    }
    if (lba >= ctx->config.total_lbas || lba >= taa->total_lbas) {
        IO_ERR_TRACE("L=ftl_write_page_mt site=oob-lba lba=%llu rc=%d",
                     (unsigned long long)lba, HFSSS_ERR_INVAL);
        return HFSSS_ERR_INVAL;
    }

    old_ppn.raw = 0;
    had_old = ftl_map_lookup(&ctx->runtime_map, lba, &old_ppn) == HFSSS_OK;
    if (!had_old) {
        had_old = taa_lookup(taa, lba, &old_ppn) == HFSSS_OK;
    }

    stream = ftl_stream_select_host_write(&ctx->stream_mgr, lba, had_old);
    if (!stream) {
        return HFSSS_ERR_INVAL;
    }
    ret = ftl_prepare_host_stream_open(ctx, stream);
    if (ret != HFSSS_OK) {
        return ret;
    }

    ret = dsb_reserve_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
    if (ret == HFSSS_ERR_NOSPC) {
        gc_set_trigger(&ctx->gc, GC_TRIGGER_HOST_WRITE);
        (void)gc_run_mt(&ctx->gc, &ctx->block_mgr, taa, ctx->hal);
        ret = dsb_reserve_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
    }
    if (ret != HFSSS_OK) {
        IO_ERR_TRACE("L=ftl_write_page_mt site=reserve-dsb lba=%llu rc=%d",
                     (unsigned long long)lba, ret);
        return ret;
    }
    ctx->host_open_dsb = stream->open_dsb;

    phys_ch    = target.block->channel;
    phys_chip  = target.block->chip;
    phys_die   = target.block->die;
    ppn = target.ppn;

#ifdef HFSSS_DEBUG_TRACE
    TRACE_EMIT(TRACE_POINT_T3_PPN_DONE, (uint32_t)IO_OP_WRITE, lba,
               (uint64_t)ppn.raw, 0, 0);
#endif

    /* Write to NAND — no verify in MT mode (DRAM-backed, always succeeds).
     * Submit + dispatcher-driven wait on transient die-busy. The loop
     * normally exits in one or two iterations; the safety budget bounds
     * total wait if the dispatcher is unavailable. */
    for (write_retry = 0; write_retry < FTL_DISPATCH_SAFETY_RETRIES; write_retry++) {
#ifdef HFSSS_DEBUG_TRACE
        {
            size_t ps = (size_t)ctx->config.page_size;
            uint32_t crc = (data != NULL && ps > 0)
                           ? trace_crc32c(data, ps)
                           : 0;
            TRACE_EMIT(TRACE_POINT_T4_PRE_HAL, (uint32_t)IO_OP_WRITE, lba,
                       (uint64_t)ppn.raw, crc, 0);
        }
#endif
        ret = ftl_backend_submit_program(ctx, ppn, data, NULL,
                                         ftl_backend_prio_for_write(prio));

        if (ret == HFSSS_OK) {
            break;
        }
        IO_ERR_TRACE("L=ftl_write_page_mt site=hal-prog-retry lba=%llu ppn=0x%016llx retry=%d/%d rc=%d",
                     (unsigned long long)lba, (unsigned long long)ppn.raw,
                     write_retry, FTL_DISPATCH_SAFETY_RETRIES, ret);
        ctx->error.write_error_count++;
        if (ret != HFSSS_ERR_BUSY && ret != HFSSS_ERR_AGAIN) {
            continue;
        }
        if (ctx->die_disp) {
            int rc_wait = die_dispatcher_wait(ctx->die_disp,
                                              phys_ch, phys_chip, phys_die,
                                              prio, FTL_DISPATCH_SAFETY_WAIT_MS);
            if (rc_wait == HFSSS_ERR_SHUTDOWN) {
                return HFSSS_ERR_SHUTDOWN;
            }
        }
    }

    if (ret != HFSSS_OK) {
        const char *action = (ret == HFSSS_ERR_IO)    ? "mark-bad"
                           : (ret == HFSSS_ERR_BUSY ||
                              ret == HFSSS_ERR_AGAIN) ? "keep-block"
                                                      : "mark-closed";
        IO_ERR_TRACE("L=ftl_write_page_mt site=hal-prog-final lba=%llu ppn=0x%016llx rc=%d action=%s",
                     (unsigned long long)lba, (unsigned long long)ppn.raw, ret, action);
        if (target.block) {
            if (ret == HFSSS_ERR_IO) {
                block_mark_bad(&ctx->block_mgr, target.block);
            } else if (ret == HFSSS_ERR_BUSY || ret == HFSSS_ERR_AGAIN) {
                ;
            } else {
                block_mark_closed(&ctx->block_mgr, target.block);
            }
        }
        dsb_cancel_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
        ctx->host_open_dsb = stream->open_dsb;
        return ret;
    }

    ret = dsb_account_write(&ctx->dsb_mgr, &target);
    if (ret != HFSSS_OK) {
        IO_ERR_TRACE("L=ftl_write_page_mt site=account-dsb lba=%llu rc=%d",
                     (unsigned long long)lba, ret);
        dsb_cancel_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
        ctx->host_open_dsb = stream->open_dsb;
        return ret;
    }

    /* Update runtime map first, then mirror into TAA for GC scanning. */
    ret = ftl_map_update(&ctx->runtime_map, lba, ppn, &old_ppn);
    if (ret != HFSSS_OK) {
        IO_ERR_TRACE("L=ftl_write_page_mt site=runtime-map-update lba=%llu rc=%d",
                     (unsigned long long)lba, ret);
        dsb_cancel_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
        ctx->host_open_dsb = stream->open_dsb;
        return ret;
    }

    ret = taa_update(taa, lba, ppn, NULL);
    if (ret != HFSSS_OK) {
        IO_ERR_TRACE("L=ftl_write_page_mt site=taa-update lba=%llu rc=%d",
                     (unsigned long long)lba, ret);
        if (had_old) {
            (void)ftl_map_update(&ctx->runtime_map, lba, old_ppn, NULL);
        } else {
            (void)ftl_map_trim(&ctx->runtime_map, lba, NULL);
        }
        dsb_cancel_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
        ctx->host_open_dsb = stream->open_dsb;
        return ret;
    }

    ret = dsb_publish_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
    if (ret != HFSSS_OK) {
        IO_ERR_TRACE("L=ftl_write_page_mt site=commit-dsb lba=%llu rc=%d",
                     (unsigned long long)lba, ret);
        return ret;
    }
    ctx->host_open_dsb = stream->open_dsb;

    if (had_old) {
        ftl_mark_ppn_invalid(ctx, old_ppn);
    }
    ftl_append_map_log(ctx, FTL_MAP_LOG_WRITE, lba, old_ppn, ppn);

    /* Track host write pages for WAF */
    ctx->stats.host_write_pages++;

    /* Signal GC thread if needed (don't run GC inline — let the
     * dedicated GC thread handle it via gc_run_mt with TAA) */
    u64 free_blocks = block_get_free_count(&ctx->block_mgr);
    if (gc_should_trigger(&ctx->gc, free_blocks)) {
        /*
         * Tag the next gc_run_mt pass with FREE_SB_LOW before the
         * worker observes the signal, so the dispatcher can pre-empt
         * host IO if free blocks are critically scarce.
         */
        gc_set_trigger(&ctx->gc, GC_TRIGGER_FREE_SB_LOW);
        extern pthread_mutex_t *ftl_mt_gc_mutex_ptr;
        extern pthread_cond_t  *ftl_mt_gc_cond_ptr;
        if (ftl_mt_gc_mutex_ptr && ftl_mt_gc_cond_ptr) {
            pthread_mutex_lock(ftl_mt_gc_mutex_ptr);
            pthread_cond_signal(ftl_mt_gc_cond_ptr);
            pthread_mutex_unlock(ftl_mt_gc_mutex_ptr);
        }
    }

    return HFSSS_OK;
}

int ftl_write_page_mt(struct ftl_ctx *ctx, struct taa_ctx *taa,
                      u64 lba, const void *data)
{
    return ftl_write_page_mt_ex(ctx, taa, lba, data, DIE_PRIO_HOST_WRITE);
}

int ftl_trim_page_mt_ex(struct ftl_ctx *ctx, struct taa_ctx *taa,
                        u64 lba, die_priority_t prio)
{
    union ppn ppn;
    union ppn zero;
    int ret;
    bool had_mapping = false;
    (void)prio;  /* trim path does not contend on die-busy today;
                  * priority is reserved for future async-trim variants. */

    if (!ctx || !taa) {
        IO_ERR_TRACE("L=ftl_trim_page_mt site=bad-arg lba=%llu rc=%d",
                     (unsigned long long)lba, HFSSS_ERR_INVAL);
        return HFSSS_ERR_INVAL;
    }

    /* Trim runtime map first, then mirror into TAA for GC scanning. */
    zero.raw = 0;
    ret = ftl_map_trim(&ctx->runtime_map, lba, &ppn);
    if (ret != HFSSS_OK) {
        ret = taa_lookup(taa, lba, &ppn);
    }
    if (ret == HFSSS_OK) {
        ftl_mark_ppn_invalid(ctx, ppn);
        had_mapping = true;
    }

    /* Remove mapping via TAA */
    ret = taa_remove(taa, lba);
    /* Ignore NOENT — page may not be mapped */
    if (ret == HFSSS_ERR_NOENT) {
        ret = HFSSS_OK;
    }

    if (ret != HFSSS_OK) {
        IO_ERR_TRACE("L=ftl_trim_page_mt site=taa-remove lba=%llu rc=%d",
                     (unsigned long long)lba, ret);
    } else if (had_mapping) {
        (void)ftl_trim_log_append(&ctx->trim_log, lba, 1);
        ftl_append_map_log(ctx, FTL_MAP_LOG_TRIM, lba, ppn, zero);
    }
    return ret;
}

int ftl_trim_page_mt(struct ftl_ctx *ctx, struct taa_ctx *taa, u64 lba)
{
    return ftl_trim_page_mt_ex(ctx, taa, lba, DIE_PRIO_HOST_WRITE);
}

/* -------------------------------------------------------------------------
 * Profile query API (Phase 7 consumer-layer).
 *
 * These helpers let upper layers (NBD server, SSD controller shim, test
 * harnesses) reason about what the active NAND profile advertises without
 * reaching through HAL->nand->media_ctx themselves. Semantics match the
 * contract documented in include/ftl/ftl.h: NULL-profile inputs get a safe
 * legacy default so pre-Phase-7 callers keep working.
 * ------------------------------------------------------------------------- */

const struct nand_profile *ftl_get_profile(struct ftl_ctx *ctx)
{
    if (!ctx) {
        return NULL;
    }
    return ctx->profile;
}

u8 ftl_preferred_plane_batch(struct ftl_ctx *ctx)
{
    if (!ctx || !ctx->profile) {
        return 1;
    }
    u8 cap = ctx->profile->mp_rules.max_planes_per_cmd;
    return cap > 0 ? cap : 1;
}

bool ftl_supports_op(struct ftl_ctx *ctx, enum nand_cmd_opcode op)
{
    if (!ctx || !ctx->profile) {
        return true;
    }
    return nand_profile_supports_op(ctx->profile, op);
}
