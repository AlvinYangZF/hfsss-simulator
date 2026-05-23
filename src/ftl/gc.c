#include "ftl/gc.h"
#include "ftl/data_superblock.h"
#include "ftl/die_dispatcher.h"
#include "ftl/ftl_map.h"
#include "ftl/ftl_map_log.h"
#include "ftl/taa.h"
#include "hal/hal.h"
#include "media/nand.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

static u64 gc_dbg_read_fail_removes = 0;
static u64 gc_dbg_write_fail_removes = 0;

/*
 * Safety bounds for the dispatcher-driven retry loop in gc_run_mt.
 *
 * Intentionally tighter than the host-IO budget in ftl.c (2048 × 10 ms
 * = ~20 s). GC is invoked inline from the host-IO write path when CWB
 * allocation fails (NOSPC); a stuck GC pass blocks every host write
 * waiting for free space. The 8 × 50 ms = 400 ms ceiling keeps GC
 * from absorbing the entire NVMe command timeout on a single GC
 * page-move. If GC genuinely cannot make progress within 400 ms the
 * underlying error propagates to the host write, which then surfaces
 * BUSY/AGAIN and lets fio retry — a recoverable failure mode rather
 * than a multi-second stall.
 *
 * Background-thread GC (gc_thread.c) calls into the same gc_run_mt
 * helpers; the same 400 ms bound applies and is appropriate there too
 * because a stalled background GC re-enters its own scheduling loop
 * rather than holding any external resource.
 */
#define GC_DISPATCH_SAFETY_RETRIES   8
#define GC_DISPATCH_SAFETY_WAIT_MS   50

static bool gc_transient_submit_error(int ret)
{
    return ret == HFSSS_ERR_BUSY ||
           ret == HFSSS_ERR_AGAIN ||
           ret == HFSSS_ERR_SHUTDOWN;
}

/*
 * Recover the die_dispatcher pointer that the FTL layer registered on
 * the underlying NAND device. NULL when the FTL stack ran ftl_init
 * without a wired-up media stack (e.g. early unit tests); callers
 * tolerate NULL by skipping the wait step.
 */
static struct die_dispatcher *gc_get_die_dispatcher(struct hal_ctx *hal)
{
    struct nand_device *dev = hal_get_nand_device(hal);
    if (!dev) {
        return NULL;
    }
    return (struct die_dispatcher *)dev->die_ready_ctx;
}

/*
 * Wrap hal_nand_read_sync with dispatcher-driven busy-wait. Retries on
 * BUSY/AGAIN by blocking on the per-die wait queue at the GC priority
 * implied by the kick reason. Behavior on non-busy returns is identical
 * to a direct hal_nand_read_sync call.
 */
static int gc_hal_read_with_wait(struct hal_ctx *hal,
                                 struct die_dispatcher *disp,
                                 die_priority_t prio,
                                 u32 ch, u32 chip, u32 die, u32 plane,
                                 u32 block, u32 page,
                                 void *data, void *spare)
{
    int ret;
    for (int attempt = 0; attempt < GC_DISPATCH_SAFETY_RETRIES; attempt++) {
        ret = hal_nand_read_sync(hal, ch, chip, die, plane,
                                 block, page, data, spare);
        if (ret == HFSSS_OK) {
            return HFSSS_OK;
        }
        if (ret != HFSSS_ERR_BUSY && ret != HFSSS_ERR_AGAIN) {
            return ret;
        }
        if (!disp) {
            return ret;
        }
        int rc_wait = die_dispatcher_wait(disp, ch, chip, die,
                                          prio, GC_DISPATCH_SAFETY_WAIT_MS);
        if (rc_wait == HFSSS_ERR_SHUTDOWN) {
            return HFSSS_ERR_SHUTDOWN;
        }
    }
    return ret;
}

/*
 * Wrap hal_nand_program_sync with dispatcher-driven busy-wait. See
 * gc_hal_read_with_wait for the contract.
 */
static int gc_hal_program_with_wait(struct hal_ctx *hal,
                                    struct die_dispatcher *disp,
                                    die_priority_t prio,
                                    u32 ch, u32 chip, u32 die, u32 plane,
                                    u32 block, u32 page,
                                    const void *data, const void *spare)
{
    int ret;
    for (int attempt = 0; attempt < GC_DISPATCH_SAFETY_RETRIES; attempt++) {
        ret = hal_nand_program_sync(hal, ch, chip, die, plane,
                                    block, page, data, spare);
        if (ret == HFSSS_OK) {
            return HFSSS_OK;
        }
        if (ret != HFSSS_ERR_BUSY && ret != HFSSS_ERR_AGAIN) {
            return ret;
        }
        if (!disp) {
            return ret;
        }
        int rc_wait = die_dispatcher_wait(disp, ch, chip, die,
                                          prio, GC_DISPATCH_SAFETY_WAIT_MS);
        if (rc_wait == HFSSS_ERR_SHUTDOWN) {
            return HFSSS_ERR_SHUTDOWN;
        }
    }
    return ret;
}

/*
 * Wrap hal_nand_erase_sync with dispatcher-driven busy-wait. See
 * gc_hal_read_with_wait for the contract.
 */
static int gc_hal_erase_with_wait(struct hal_ctx *hal,
                                  struct die_dispatcher *disp,
                                  die_priority_t prio,
                                  u32 ch, u32 chip, u32 die, u32 plane,
                                  u32 block)
{
    int ret;
    for (int attempt = 0; attempt < GC_DISPATCH_SAFETY_RETRIES; attempt++) {
        ret = hal_nand_erase_sync(hal, ch, chip, die, plane, block);
        if (ret == HFSSS_OK) {
            return HFSSS_OK;
        }
        if (ret != HFSSS_ERR_BUSY && ret != HFSSS_ERR_AGAIN) {
            return ret;
        }
        if (!disp) {
            return ret;
        }
        int rc_wait = die_dispatcher_wait(disp, ch, chip, die,
                                          prio, GC_DISPATCH_SAFETY_WAIT_MS);
        if (rc_wait == HFSSS_ERR_SHUTDOWN) {
            return HFSSS_ERR_SHUTDOWN;
        }
    }
    return ret;
}

int gc_init(struct gc_ctx *ctx, enum gc_policy policy, u32 threshold, u32 hiwater, u32 lowater)
{
    int ret;

    if (!ctx) {
        return HFSSS_ERR_INVAL;
    }

    memset(ctx, 0, sizeof(*ctx));

    /* Initialize lock */
    ret = mutex_init(&ctx->lock);
    if (ret != HFSSS_OK) {
        return ret;
    }

    ctx->policy = policy;
    ctx->threshold = threshold;
    ctx->hiwater = hiwater;
    ctx->lowater = lowater;
    ctx->victim = NULL;
    ctx->running = false;
    ctx->gc_count = 0;
    ctx->moved_pages = 0;
    ctx->reclaimed_blocks = 0;
    ctx->gc_write_pages = 0;
    ctx->dst_block = NULL;
    ctx->dst_page = 0;
    /*
     * Default trigger preserves pre-T6 behavior: GC submits at the
     * same priority class as host writes, so the dispatcher does not
     * differentiate until a kick site explicitly tags otherwise.
     */
    ctx->current_trigger = GC_TRIGGER_HOST_WRITE;

    return HFSSS_OK;
}

void gc_set_trigger(struct gc_ctx *ctx, gc_trigger_t trigger)
{
    if (!ctx) {
        return;
    }
    mutex_lock(&ctx->lock, 0);
    ctx->current_trigger = trigger;
    mutex_unlock(&ctx->lock);
}

void gc_cleanup(struct gc_ctx *ctx)
{
    if (!ctx) {
        return;
    }

    mutex_lock(&ctx->lock, 0);
    /* Detach the admit callback before tear-down so no in-flight
     * gc_run_mt call can deref a soon-to-be-freed cb_ctx. */
    ctx->admit_gc_fn  = NULL;
    ctx->admit_gc_ctx = NULL;
    mutex_unlock(&ctx->lock);
    mutex_cleanup(&ctx->lock);

    memset(ctx, 0, sizeof(*ctx));
}

void gc_attach_admit_cb(struct gc_ctx *ctx,
                        gc_admit_gc_fn fn, void *cb_ctx)
{
    if (!ctx) {
        return;
    }
    mutex_lock(&ctx->lock, 0);
    ctx->admit_gc_fn  = fn;
    ctx->admit_gc_ctx = cb_ctx;
    mutex_unlock(&ctx->lock);
}

void gc_attach_dsb(struct gc_ctx *ctx, struct ftl_dsb_mgr *dsb_mgr,
                   struct ftl_data_superblock **gc_open_dsb)
{
    if (!ctx) {
        return;
    }

    mutex_lock(&ctx->lock, 0);
    ctx->dsb_mgr = dsb_mgr;
    ctx->gc_open_dsb = gc_open_dsb;
    mutex_unlock(&ctx->lock);
}

void gc_attach_runtime_map(struct gc_ctx *ctx, struct ftl_map_ctx *runtime_map)
{
    if (!ctx) {
        return;
    }

    mutex_lock(&ctx->lock, 0);
    ctx->runtime_map = runtime_map;
    mutex_unlock(&ctx->lock);
}

void gc_attach_map_log(struct gc_ctx *ctx, struct ftl_map_log *map_log)
{
    if (!ctx) {
        return;
    }

    mutex_lock(&ctx->lock, 0);
    ctx->map_log = map_log;
    mutex_unlock(&ctx->lock);
}

bool gc_should_trigger(struct gc_ctx *ctx, u64 free_blocks)
{
    return ctx && free_blocks <= ctx->threshold;
}

static bool gc_dsb_contains_ppn(const struct ftl_data_superblock *dsb,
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

/*
 * Encode a physical page address into a PPN value matching the ftl.c bit layout:
 *   channel:6  chip:4  die:3  plane:2  block:12  page:10
 */
static union ppn gc_encode_ppn(u32 channel, u32 chip, u32 die, u32 plane,
                                u32 block, u32 page)
{
    union ppn ppn;
    ppn.raw = 0;
    ppn.bits.channel = channel;
    ppn.bits.chip    = chip;
    ppn.bits.die     = die;
    ppn.bits.plane   = plane;
    ppn.bits.block   = block;
    ppn.bits.page    = page;
    return ppn;
}

int gc_run(struct gc_ctx *ctx, struct block_mgr *block_mgr, struct mapping_ctx *mapping_ctx,
           void *hal_ctx)
{
    struct hal_ctx *hal = (struct hal_ctx *)hal_ctx;
    struct block_desc *victim;
    u64 moved = 0;
    u64 reclaimed = 0;
    u8 *page_buf = NULL;
    int ret;

    if (!ctx || !block_mgr) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&ctx->lock, 0);

    if (ctx->running) {
        mutex_unlock(&ctx->lock);
        return HFSSS_ERR_BUSY;
    }

    ctx->running = true;
    mutex_unlock(&ctx->lock);

    /* Find victim block */
    victim = block_find_victim(block_mgr, ctx->policy);
    if (!victim) {
        mutex_lock(&ctx->lock, 0);
        ctx->running = false;
        mutex_unlock(&ctx->lock);
        return HFSSS_ERR_NOENT;
    }

    /* Mark block for GC */
    ret = block_mark_gc(block_mgr, victim);
    if (ret != HFSSS_OK) {
        mutex_lock(&ctx->lock, 0);
        ctx->running = false;
        mutex_unlock(&ctx->lock);
        return ret;
    }

    /*
     * Relocate all live pages from the victim block before reclaiming it.
     *
     * The destination block (ctx->dst_block) is kept open across GC cycles
     * so that multiple victims can share a single destination block.  This
     * achieves net-positive block reclamation even at high utilisation
     * ratios: if each victim contributes V valid pages (V < pages_per_block),
     * ceil(pages_per_block / V) victims fill one destination block and free
     * the same number of victim blocks, for a net gain of
     * ceil(pages_per_block / V) - 1 blocks per destination cycle.
     *
     * On resource exhaustion (no free block for a new destination) the
     * relocation stops after partially processing the current victim.  The
     * L2P updates already applied remain valid; the victim is restored to the
     * closed list with fewer live pages than before and will be retried on
     * the next GC call.
     */
    if (mapping_ctx && hal && hal->nand) {
        u32 pages_per_block = hal->nand->pages_per_block;
        u32 page_size       = hal->nand->page_size;

        page_buf = (u8 *)malloc(page_size);
        if (!page_buf) {
            /* Cannot relocate without a buffer — fall through to the
             * invalidation path below so we at least do not corrupt data
             * by silently reusing the block with stale L2P entries. */
            goto invalidate_mappings;
        }

        bool reloc_aborted = false;

        /*
         * Scan the L2P table to discover live pages in the victim block.
         * The L2P table is authoritative; P2L reverse lookups are skipped
         * because the flat hash table has no collision resolution.
         */
        for (u64 lba = 0; lba < mapping_ctx->l2p_size; lba++) {
            union ppn src_ppn;

            /* Check whether this LBA lives in the victim block. */
            if (mapping_l2p(mapping_ctx, lba, &src_ppn) != HFSSS_OK) {
                continue;
            }
            if (src_ppn.bits.channel != victim->channel ||
                src_ppn.bits.chip    != victim->chip    ||
                src_ppn.bits.die     != victim->die     ||
                src_ppn.bits.plane   != victim->plane   ||
                src_ppn.bits.block   != victim->block_id) {
                continue;
            }

            u32 pg = src_ppn.bits.page;

            /* Page is live.  Read it from NAND (spare area carries PI metadata). */
            u8 spare_buf[64];
            memset(spare_buf, 0xFF, sizeof(spare_buf));
            ret = hal_nand_read_sync(hal,
                                     victim->channel, victim->chip,
                                     victim->die, victim->plane,
                                     victim->block_id, pg,
                                     page_buf, spare_buf);
            if (ret != HFSSS_OK) {
                gc_dbg_read_fail_removes++;
                if (gc_dbg_read_fail_removes <= 3) {
                    fprintf(stderr, "[GC_DBG] read fail: lba=%llu pg=%u "
                            "victim(ch=%u blk=%u) ret=%d\n",
                            (unsigned long long)lba, pg,
                            victim->channel, victim->block_id, ret);
                }
                mapping_remove(mapping_ctx, lba);
                continue;
            }

            /* Ensure the persistent destination block has room. */
            if (!ctx->dst_block || ctx->dst_page >= pages_per_block) {
                if (ctx->dst_block) {
                    /* Current destination is full; close it. */
                    block_mark_closed(block_mgr, ctx->dst_block);
                    ctx->dst_block = NULL;
                }
                ctx->dst_block = block_alloc_for_channel_plane(block_mgr,
                                                               victim->channel,
                                                               victim->plane);
                if (!ctx->dst_block) {
                    /*
                     * No free blocks available for a new destination.
                     * L2P updates applied so far remain valid.  Restore
                     * the victim to CLOSED so it can be retried later.
                     */
                    reloc_aborted = true;
                    break;
                }
                ctx->dst_page = 0;

                /* Erase the newly allocated destination block. */
                ret = hal_nand_erase_sync(hal,
                                          ctx->dst_block->channel,
                                          ctx->dst_block->chip,
                                          ctx->dst_block->die,
                                          ctx->dst_block->plane,
                                          ctx->dst_block->block_id);
                if (ret != HFSSS_OK) {
                    block_mark_bad(block_mgr, ctx->dst_block);
                    ctx->dst_block = NULL;
                    reloc_aborted = true;
                    break;
                }
            }

            /* Write the live page to the destination block.
             * Pass through spare_buf to preserve T10 PI metadata. */
            ret = hal_nand_program_sync(hal,
                                        ctx->dst_block->channel,
                                        ctx->dst_block->chip,
                                        ctx->dst_block->die,
                                        ctx->dst_block->plane,
                                        ctx->dst_block->block_id,
                                        ctx->dst_page,
                                        page_buf, spare_buf);
            if (ret != HFSSS_OK) {
                gc_dbg_write_fail_removes++;
                if (gc_dbg_write_fail_removes <= 3) {
                    fprintf(stderr, "[GC_DBG] write fail: lba=%llu dst_pg=%u "
                            "dst(ch=%u blk=%u) ret=%d\n",
                            (unsigned long long)lba, ctx->dst_page,
                            ctx->dst_block->channel, ctx->dst_block->block_id,
                            ret);
                }
                mapping_remove(mapping_ctx, lba);
                ctx->dst_page++;
                continue;
            }

            /* Update L2P to point to the new physical location. */
            union ppn dst_ppn = gc_encode_ppn(ctx->dst_block->channel,
                                               ctx->dst_block->chip,
                                               ctx->dst_block->die,
                                               ctx->dst_block->plane,
                                               ctx->dst_block->block_id,
                                               ctx->dst_page);
            union ppn old_ppn;
            mapping_update(mapping_ctx, lba, dst_ppn, &old_ppn);

            atomic_fetch_add_explicit(&ctx->dst_block->valid_page_count, 1,
                                      memory_order_relaxed);
            ctx->dst_page++;
            moved++;
        }

        free(page_buf);
        page_buf = NULL;

        if (reloc_aborted) {
            /*
             * Partial relocation: L2P is consistent for the pages already
             * moved.  Restore the victim to CLOSED so it can be picked up
             * again once more space is available.
             */
            block_unmark_gc(block_mgr, victim);
            mutex_lock(&ctx->lock, 0);
            ctx->gc_write_pages += moved;
            ctx->gc_count++;
            ctx->moved_pages += moved;
            ctx->running = false;
            mutex_unlock(&ctx->lock);
            return HFSSS_ERR_NOSPC;
        }

        /*
         * Do NOT close ctx->dst_block here — it stays open so the next GC
         * cycle can continue filling it, achieving net-positive reclamation.
         */
        goto erase_and_free;
    }

invalidate_mappings:
    /*
     * Fallback: no HAL or mapping available.  Scan the L2P table and
     * invalidate every entry that points into the victim block.  This
     * turns a silent corruption into a detectable NOENT on read.
     */
    if (mapping_ctx) {
        for (u64 lba = 0; lba < mapping_ctx->l2p_size; lba++) {
            union ppn ppn;
            if (mapping_l2p(mapping_ctx, lba, &ppn) != HFSSS_OK) {
                continue;
            }
            if (ppn.bits.channel == victim->channel &&
                ppn.bits.chip    == victim->chip    &&
                ppn.bits.die     == victim->die     &&
                ppn.bits.plane   == victim->plane   &&
                ppn.bits.block   == victim->block_id) {
                mapping_remove(mapping_ctx, lba);
            }
        }
    }

erase_and_free:
    /* Erase the victim block on NAND.  If the erase fails the block has
     * worn out; permanently retire it rather than returning it to the free
     * pool where it would cause repeated IO errors on future writes. */
    if (hal) {
        ret = hal_nand_erase_sync(hal,
                                  victim->channel, victim->chip,
                                  victim->die, victim->plane,
                                  victim->block_id);
        if (ret != HFSSS_OK) {
            block_mark_bad(block_mgr, victim);
            /* Track GC write pages for WAF */
            ctx->gc_write_pages += moved;
            mutex_lock(&ctx->lock, 0);
            ctx->gc_count++;
            ctx->moved_pages += moved;
            ctx->running = false;
            mutex_unlock(&ctx->lock);
            return HFSSS_OK;
        }
    }

    /* Track GC write pages for WAF */
    ctx->gc_write_pages += moved;

    /* Return victim block to the free pool. */
    atomic_store_explicit(&victim->valid_page_count, 0, memory_order_relaxed);
    atomic_store_explicit(&victim->invalid_page_count, 0, memory_order_relaxed);
    ret = block_free(block_mgr, victim);
    if (ret == HFSSS_OK) {
        reclaimed = 1;
    }

    /* Update GC stats */
    mutex_lock(&ctx->lock, 0);
    ctx->gc_count++;
    ctx->moved_pages += moved;
    ctx->reclaimed_blocks += reclaimed;
    ctx->running = false;
    mutex_unlock(&ctx->lock);

    return HFSSS_OK;
}

static int gc_run_mt_dsb(struct gc_ctx *ctx, struct block_mgr *block_mgr,
                         struct taa_ctx *taa, struct hal_ctx *hal)
{
    struct ftl_data_superblock *victim;
    struct die_dispatcher *disp;
    gc_admit_gc_fn admit_fn;
    void *admit_ctx;
    gc_trigger_t trigger;
    die_priority_t prio;
    u8 *page_buf = NULL;
    u64 moved = 0;
    u64 reclaimed = 0;
    int ret = HFSSS_OK;
    int abort_rc = HFSSS_ERR_NOSPC;

    mutex_lock(&ctx->lock, 0);
    if (ctx->running) {
        mutex_unlock(&ctx->lock);
        return HFSSS_ERR_BUSY;
    }
    ctx->running = true;
    admit_fn = ctx->admit_gc_fn;
    admit_ctx = ctx->admit_gc_ctx;
    trigger = ctx->current_trigger;
    mutex_unlock(&ctx->lock);

    prio = die_dispatcher_prio_for_gc(trigger);
    disp = gc_get_die_dispatcher(hal);

    victim = dsb_find_victim(ctx->dsb_mgr, ctx->policy);
    if (!victim) {
        ret = HFSSS_ERR_NOENT;
        goto out_stats;
    }

    ret = dsb_mark_gc(ctx->dsb_mgr, victim);
    if (ret != HFSSS_OK) {
        goto out_stats;
    }

    if (hal && hal->nand) {
        u32 page_size = hal->nand->page_size;

        page_buf = (u8 *)malloc(page_size);
        if (!page_buf) {
            dsb_unmark_gc(ctx->dsb_mgr, victim);
            ret = HFSSS_ERR_NOMEM;
            goto out_stats;
        }

        for (u64 lba = 0; lba < taa->total_lbas; lba++) {
            struct ftl_dsb_write_target target;
            union ppn src_ppn;
            u8 spare_buf[64];
            bool reloc_installed = false;

            if (admit_fn) {
                struct timespec ts;
                u64 now_ns;

                clock_gettime(CLOCK_MONOTONIC, &ts);
                now_ns = (u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec;
                if (!admit_fn(admit_ctx, now_ns)) {
                    mutex_lock(&ctx->lock, 0);
                    ctx->det_window_rejects++;
                    mutex_unlock(&ctx->lock);
                    dsb_unmark_gc(ctx->dsb_mgr, victim);
                    ret = abort_rc;
                    goto out_free;
                }
            }

            if (taa_lookup(taa, lba, &src_ppn) != HFSSS_OK) {
                continue;
            }
            if (!gc_dsb_contains_ppn(victim, src_ppn)) {
                continue;
            }

            memset(spare_buf, 0xFF, sizeof(spare_buf));
            ret = gc_hal_read_with_wait(hal, disp, prio,
                                        src_ppn.bits.channel,
                                        src_ppn.bits.chip,
                                        src_ppn.bits.die,
                                        src_ppn.bits.plane,
                                        src_ppn.bits.block,
                                        src_ppn.bits.page,
                                        page_buf, spare_buf);
            if (ret != HFSSS_OK) {
                if (gc_transient_submit_error(ret)) {
                    dsb_unmark_gc(ctx->dsb_mgr, victim);
                    goto out_free;
                }
                if (ctx->runtime_map) {
                    (void)ftl_map_trim(ctx->runtime_map, lba, NULL);
                }
                taa_remove(taa, lba);
                dsb_mark_ppn_invalid(ctx->dsb_mgr, src_ppn);
                continue;
            }

            ret = dsb_reserve_write(ctx->dsb_mgr, ctx->gc_open_dsb, &target);
            if (ret != HFSSS_OK) {
                dsb_unmark_gc(ctx->dsb_mgr, victim);
                goto out_free;
            }

            ret = gc_hal_program_with_wait(hal, disp, prio,
                                           target.ppn.bits.channel,
                                           target.ppn.bits.chip,
                                           target.ppn.bits.die,
                                           target.ppn.bits.plane,
                                           target.ppn.bits.block,
                                           target.ppn.bits.page,
                                           page_buf, spare_buf);
            if (ret != HFSSS_OK) {
                if (gc_transient_submit_error(ret)) {
                    dsb_cancel_write(ctx->dsb_mgr, ctx->gc_open_dsb, &target);
                    dsb_unmark_gc(ctx->dsb_mgr, victim);
                    goto out_free;
                }
                if (ret == HFSSS_ERR_IO) {
                    block_mark_bad(block_mgr, target.block);
                } else {
                    block_mark_closed(block_mgr, target.block);
                }
                dsb_cancel_write(ctx->dsb_mgr, ctx->gc_open_dsb, &target);
                if (ctx->runtime_map) {
                    (void)ftl_map_trim(ctx->runtime_map, lba, NULL);
                }
                taa_remove(taa, lba);
                dsb_mark_ppn_invalid(ctx->dsb_mgr, src_ppn);
                continue;
            }

            ret = dsb_account_write(ctx->dsb_mgr, &target);
            if (ret != HFSSS_OK) {
                dsb_cancel_write(ctx->dsb_mgr, ctx->gc_open_dsb, &target);
                dsb_unmark_gc(ctx->dsb_mgr, victim);
                goto out_free;
            }

            if (ctx->runtime_map) {
                ret = ftl_map_update_if_equal(ctx->runtime_map, lba, src_ppn,
                                              target.ppn, &reloc_installed);
                if (ret != HFSSS_OK) {
                    dsb_cancel_write(ctx->dsb_mgr, ctx->gc_open_dsb, &target);
                    dsb_unmark_gc(ctx->dsb_mgr, victim);
                    goto out_free;
                }
            }
            bool taa_reloc_installed = false;
            ret = taa_update_if_equal(taa, lba, src_ppn, target.ppn,
                                      &taa_reloc_installed);
            if (ret != HFSSS_OK) {
                dsb_cancel_write(ctx->dsb_mgr, ctx->gc_open_dsb, &target);
                dsb_unmark_gc(ctx->dsb_mgr, victim);
                goto out_free;
            }
            if (!ctx->runtime_map) {
                reloc_installed = taa_reloc_installed;
            }

            if (reloc_installed) {
                ret = dsb_publish_write(ctx->dsb_mgr, ctx->gc_open_dsb,
                                        &target);
                if (ret != HFSSS_OK) {
                    dsb_unmark_gc(ctx->dsb_mgr, victim);
                    goto out_free;
                }
                if (ctx->map_log) {
                    (void)ftl_map_log_append(ctx->map_log,
                                             FTL_MAP_LOG_GC_REMAP, lba,
                                             src_ppn, target.ppn, NULL);
                }
                dsb_mark_ppn_invalid(ctx->dsb_mgr, src_ppn);
                moved++;
            } else {
                dsb_cancel_write(ctx->dsb_mgr, ctx->gc_open_dsb, &target);
                if (ctx->map_log) {
                    (void)ftl_map_log_append(ctx->map_log,
                                             FTL_MAP_LOG_GC_SKIP, lba,
                                             src_ppn, target.ppn, NULL);
                }
            }
        }
    }

    if (hal) {
        for (u32 i = 0; i < victim->member_count; i++) {
            struct ftl_dsb_member *member = &victim->members[i];

            if (!member->active || !member->block) {
                continue;
            }

            ret = gc_hal_erase_with_wait(hal, disp, prio,
                                         member->channel,
                                         member->chip,
                                         member->die,
                                         member->plane,
                                         member->block->block_id);
            if (ret != HFSSS_OK) {
                if (gc_transient_submit_error(ret)) {
                    dsb_unmark_gc(ctx->dsb_mgr, victim);
                    goto out_free;
                }
                block_mark_bad(block_mgr, member->block);
                continue;
            }
            reclaimed++;
        }
    }

    ret = dsb_free(ctx->dsb_mgr, victim);

out_free:
    free(page_buf);

out_stats:
    mutex_lock(&ctx->lock, 0);
    if (ret == HFSSS_OK || moved > 0 || reclaimed > 0) {
        ctx->gc_write_pages += moved;
        ctx->gc_count++;
        ctx->moved_pages += moved;
        ctx->reclaimed_blocks += reclaimed;
    }
    ctx->running = false;
    mutex_unlock(&ctx->lock);

    return ret;
}

int gc_run_mt(struct gc_ctx *ctx, struct block_mgr *block_mgr,
              struct taa_ctx *taa, void *hal_ctx)
{
    struct hal_ctx *hal = (struct hal_ctx *)hal_ctx;
    struct block_desc *victim;
    u64 moved = 0;
    u64 reclaimed = 0;
    u8 *page_buf = NULL;
    int ret;
    int abort_rc = HFSSS_ERR_NOSPC;

    if (!ctx || !block_mgr || !taa) {
        return HFSSS_ERR_INVAL;
    }

    if (ctx->dsb_mgr && ctx->dsb_mgr->enabled && ctx->gc_open_dsb) {
        return gc_run_mt_dsb(ctx, block_mgr, taa, hal);
    }

    /*
     * Snapshot admission callback under ctx->lock. Holding locals for
     * the duration of the move loop closes the ABA race with
     * gc_attach_admit_cb, which writes the same fields under the lock.
     * Callers that need to change the binding mid-run must detach
     * first (the contract documented in gc_attach_admit_cb). Snapshot
     * also includes the running-flag acquisition so a concurrent
     * gc_run_mt is rejected before the GC_MODE is observed.
     */
    gc_admit_gc_fn admit_fn;
    void          *admit_ctx;
    gc_trigger_t   trigger;
    mutex_lock(&ctx->lock, 0);
    if (ctx->running) {
        mutex_unlock(&ctx->lock);
        return HFSSS_ERR_BUSY;
    }
    ctx->running = true;
    admit_fn  = ctx->admit_gc_fn;
    admit_ctx = ctx->admit_gc_ctx;
    trigger   = ctx->current_trigger;
    mutex_unlock(&ctx->lock);

    /*
     * Snapshot the trigger -> priority mapping under ctx->lock above
     * so the entire run uses one consistent priority class even if a
     * concurrent gc_set_trigger arrives mid-pass. The dispatcher hop
     * is consulted only when hal_nand_*_sync returns BUSY/AGAIN, so
     * NULL dispatcher leaves behavior identical to a plain HAL call.
     */
    die_priority_t prio = die_dispatcher_prio_for_gc(trigger);
    struct die_dispatcher *disp = gc_get_die_dispatcher(hal);

    victim = block_find_victim(block_mgr, ctx->policy);
    if (!victim) {
        mutex_lock(&ctx->lock, 0);
        ctx->running = false;
        mutex_unlock(&ctx->lock);
        return HFSSS_ERR_NOENT;
    }

    ret = block_mark_gc(block_mgr, victim);
    if (ret != HFSSS_OK) {
        mutex_lock(&ctx->lock, 0);
        ctx->running = false;
        mutex_unlock(&ctx->lock);
        return ret;
    }

    if (!hal || !hal->nand) {
        goto erase_and_free_mt;
    }

    u32 pages_per_block = hal->nand->pages_per_block;
    u32 page_size       = hal->nand->page_size;

    page_buf = (u8 *)malloc(page_size);
    if (!page_buf) {
        goto erase_and_free_mt;
    }

    bool reloc_aborted = false;

    for (u64 lba = 0; lba < taa->total_lbas; lba++) {
        union ppn src_ppn;

        /*
         * Duty-cycle enforcement (HLD_02 §11.3.3). The admit callback
         * is consulted once per LBA-scan iteration — not strictly per
         * live page — so a rejection aborts the run as soon as the
         * policy flips, even if the current block happens to have no
         * live pages. This is the safer-of-two-granularities choice:
         *   - per-LBA: promptly observes a mid-run window flip,
         *     at the cost of extra calls on sparse victims.
         *   - per-movable-page: minimal calls, but a long sparse
         *     scan ahead of a live page could keep moving pages
         *     even after HOST_IO re-opens.
         * admit_fn/admit_ctx are the pre-loop snapshot to close the
         * race with gc_attach_admit_cb.
         */
        if (admit_fn) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            u64 now_ns = (u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec;
            if (!admit_fn(admit_ctx, now_ns)) {
                mutex_lock(&ctx->lock, 0);
                ctx->det_window_rejects++;
                mutex_unlock(&ctx->lock);
                abort_rc = HFSSS_ERR_NOSPC;
                reloc_aborted = true;
                break;
            }
        }

        if (taa_lookup(taa, lba, &src_ppn) != HFSSS_OK) {
            continue;
        }
        if (src_ppn.bits.channel != victim->channel ||
            src_ppn.bits.chip    != victim->chip    ||
            src_ppn.bits.die     != victim->die     ||
            src_ppn.bits.plane   != victim->plane   ||
            src_ppn.bits.block   != victim->block_id) {
            continue;
        }

        u8 spare_buf[64];
        memset(spare_buf, 0xFF, sizeof(spare_buf));
        ret = gc_hal_read_with_wait(hal, disp, prio,
                                    victim->channel, victim->chip,
                                    victim->die, victim->plane,
                                    victim->block_id, src_ppn.bits.page,
                                    page_buf, spare_buf);
        if (ret != HFSSS_OK) {
            if (gc_transient_submit_error(ret)) {
                abort_rc = ret;
                reloc_aborted = true;
                break;
            }
            if (ctx->runtime_map) {
                (void)ftl_map_trim(ctx->runtime_map, lba, NULL);
            }
            taa_remove(taa, lba);
            continue;
        }

        if (!ctx->dst_block || ctx->dst_page >= pages_per_block) {
            if (ctx->dst_block) {
                block_mark_closed(block_mgr, ctx->dst_block);
                ctx->dst_block = NULL;
            }
            ctx->dst_block = block_alloc_for_channel_plane(block_mgr,
                                                           victim->channel,
                                                           victim->plane);
            if (!ctx->dst_block) {
                abort_rc = HFSSS_ERR_NOSPC;
                reloc_aborted = true;
                break;
            }
            ctx->dst_page = 0;

            ret = gc_hal_erase_with_wait(hal, disp, prio,
                                         ctx->dst_block->channel,
                                         ctx->dst_block->chip,
                                         ctx->dst_block->die,
                                         ctx->dst_block->plane,
                                         ctx->dst_block->block_id);
            if (ret != HFSSS_OK) {
                if (gc_transient_submit_error(ret)) {
                    abort_rc = ret;
                    reloc_aborted = true;
                    break;
                }
                block_mark_bad(block_mgr, ctx->dst_block);
                ctx->dst_block = NULL;
                abort_rc = ret;
                reloc_aborted = true;
                break;
            }
        }

        ret = gc_hal_program_with_wait(hal, disp, prio,
                                       ctx->dst_block->channel,
                                       ctx->dst_block->chip,
                                       ctx->dst_block->die,
                                       ctx->dst_block->plane,
                                       ctx->dst_block->block_id,
                                       ctx->dst_page,
                                       page_buf, spare_buf);
        if (ret != HFSSS_OK) {
            if (gc_transient_submit_error(ret)) {
                abort_rc = ret;
                reloc_aborted = true;
                break;
            }
            if (ctx->runtime_map) {
                (void)ftl_map_trim(ctx->runtime_map, lba, NULL);
            }
            taa_remove(taa, lba);
            ctx->dst_page++;
            continue;
        }

        union ppn dst_ppn;
        dst_ppn.raw = 0;
        dst_ppn.bits.channel = ctx->dst_block->channel;
        dst_ppn.bits.chip    = ctx->dst_block->chip;
        dst_ppn.bits.die     = ctx->dst_block->die;
        dst_ppn.bits.plane   = ctx->dst_block->plane;
        dst_ppn.bits.block   = ctx->dst_block->block_id;
        dst_ppn.bits.page    = ctx->dst_page;

        /*
         * Compare-and-swap L2P from src_ppn to dst_ppn. If a host writer
         * overwrote the LBA between our taa_lookup above and this point,
         * src_ppn is now stale and our dst copy is stale too. Leave the
         * host's newer write alone, consume the dst page slot (NAND was
         * already programmed), and skip the valid_page_count increment.
         * The wasted dst page is implicitly invalid (no L2P reference)
         * and will be reclaimed on the next GC pass over dst_block.
         */
        bool reloc_installed = false;
        if (ctx->runtime_map) {
            ftl_map_update_if_equal(ctx->runtime_map, lba, src_ppn,
                                    dst_ppn, &reloc_installed);
        }
        bool taa_reloc_installed = false;
        taa_update_if_equal(taa, lba, src_ppn, dst_ppn,
                            &taa_reloc_installed);
        if (!ctx->runtime_map) {
            reloc_installed = taa_reloc_installed;
        }

        ctx->dst_page++;

        if (!reloc_installed) {
            if (ctx->map_log) {
                (void)ftl_map_log_append(ctx->map_log,
                                         FTL_MAP_LOG_GC_SKIP, lba,
                                         src_ppn, dst_ppn, NULL);
            }
            continue;
        }

        if (ctx->map_log) {
            (void)ftl_map_log_append(ctx->map_log,
                                     FTL_MAP_LOG_GC_REMAP, lba,
                                     src_ppn, dst_ppn, NULL);
        }
        atomic_fetch_add_explicit(&ctx->dst_block->valid_page_count, 1,
                                  memory_order_relaxed);
        moved++;
    }

    free(page_buf);

    if (reloc_aborted) {
        block_unmark_gc(block_mgr, victim);
        mutex_lock(&ctx->lock, 0);
        ctx->gc_write_pages += moved;
        ctx->gc_count++;
        ctx->moved_pages += moved;
        ctx->running = false;
        mutex_unlock(&ctx->lock);
        return abort_rc;
    }

erase_and_free_mt:
    if (hal) {
        ret = gc_hal_erase_with_wait(hal, disp, prio,
                                     victim->channel, victim->chip,
                                     victim->die, victim->plane,
                                     victim->block_id);
        if (ret != HFSSS_OK) {
            if (gc_transient_submit_error(ret)) {
                block_unmark_gc(block_mgr, victim);
                ctx->gc_write_pages += moved;
                mutex_lock(&ctx->lock, 0);
                ctx->gc_count++;
                ctx->moved_pages += moved;
                ctx->running = false;
                mutex_unlock(&ctx->lock);
                return ret;
            }
            block_mark_bad(block_mgr, victim);
            ctx->gc_write_pages += moved;
            mutex_lock(&ctx->lock, 0);
            ctx->gc_count++;
            ctx->moved_pages += moved;
            ctx->running = false;
            mutex_unlock(&ctx->lock);
            return HFSSS_OK;
        }
    }

    ctx->gc_write_pages += moved;
    atomic_store_explicit(&victim->valid_page_count, 0, memory_order_relaxed);
    atomic_store_explicit(&victim->invalid_page_count, 0, memory_order_relaxed);
    ret = block_free(block_mgr, victim);
    if (ret == HFSSS_OK) {
        reclaimed = 1;
    }

    mutex_lock(&ctx->lock, 0);
    ctx->gc_count++;
    ctx->moved_pages += moved;
    ctx->reclaimed_blocks += reclaimed;
    ctx->running = false;
    mutex_unlock(&ctx->lock);

    return HFSSS_OK;
}

void gc_print_debug_stats(void)
{
    fprintf(stderr, "[GC_DBG] mapping_remove: read_fail=%llu write_fail=%llu\n",
            (unsigned long long)gc_dbg_read_fail_removes,
            (unsigned long long)gc_dbg_write_fail_removes);
}

void gc_get_stats(struct gc_ctx *ctx, u64 *gc_count, u64 *moved_pages, u64 *reclaimed_blocks, u64 *gc_write_pages)
{
    if (!ctx) {
        return;
    }

    mutex_lock(&ctx->lock, 0);

    if (gc_count) *gc_count = ctx->gc_count;
    if (moved_pages) *moved_pages = ctx->moved_pages;
    if (reclaimed_blocks) *reclaimed_blocks = ctx->reclaimed_blocks;
    if (gc_write_pages) *gc_write_pages = ctx->gc_write_pages;

    mutex_unlock(&ctx->lock);
}

/*
 * Close the persistent GC destination block if one is currently open.
 * Must be called during flush and cleanup so the block enters the closed
 * list and becomes eligible for future GC victim selection.
 */
void gc_flush_dst(struct gc_ctx *ctx, struct block_mgr *block_mgr)
{
    if (!ctx || !block_mgr || !ctx->dst_block) {
        return;
    }

    if (ctx->dst_block->state == FTL_BLOCK_OPEN) {
        block_mark_closed(block_mgr, ctx->dst_block);
    }

    ctx->dst_block = NULL;
    ctx->dst_page  = 0;
}
