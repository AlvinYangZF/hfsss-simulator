#include "ftl/data_superblock.h"

#include <stdlib.h>
#include <string.h>

#include "ftl/ftl.h"

#ifndef U64_MAX
#define U64_MAX ((u64)-1)
#endif

static u32 dsb_min_u32(u32 a, u32 b)
{
    return a < b ? a : b;
}

static u64 dsb_count_load(_Atomic u64 *counter)
{
    return atomic_load_explicit(counter, memory_order_relaxed);
}

static void dsb_count_store(_Atomic u64 *counter, u64 value)
{
    atomic_store_explicit(counter, value, memory_order_relaxed);
}

static void dsb_count_inc(_Atomic u64 *counter)
{
    atomic_fetch_add_explicit(counter, 1, memory_order_relaxed);
}

static void dsb_count_dec_if_nonzero(_Atomic u64 *counter)
{
    u64 current = dsb_count_load(counter);

    while (current > 0) {
        if (atomic_compare_exchange_weak_explicit(counter, &current,
                                                  current - 1,
                                                  memory_order_relaxed,
                                                  memory_order_relaxed)) {
            return;
        }
    }
}

static void dsb_list_add_head(struct ftl_data_superblock **list,
                              struct ftl_data_superblock *dsb)
{
    if (!list || !dsb) {
        return;
    }

    dsb->next = *list;
    dsb->prev = NULL;
    if (*list) {
        (*list)->prev = dsb;
    }
    *list = dsb;
}

static void dsb_list_remove(struct ftl_data_superblock **list,
                            struct ftl_data_superblock *dsb)
{
    if (!list || !dsb) {
        return;
    }

    if (dsb->prev) {
        dsb->prev->next = dsb->next;
    } else {
        *list = dsb->next;
    }
    if (dsb->next) {
        dsb->next->prev = dsb->prev;
    }
    dsb->next = NULL;
    dsb->prev = NULL;
}

static u32 dsb_lane_id(const struct ftl_dsb_mgr *mgr,
                       u32 channel, u32 chip, u32 die, u32 plane)
{
    struct block_mgr *blocks = mgr->block_mgr;

    return (((channel * blocks->chips_per_channel + chip) *
             blocks->dies_per_chip + die) *
            blocks->planes_per_die + plane);
}

static void dsb_reset_group(struct ftl_data_superblock *dsb)
{
    memset(dsb->members, 0, sizeof(dsb->members));
    dsb->member_count = 0;
    dsb->data_member_count = 0;
    dsb->parity_member_count = 0;
    dsb->write_row = 0;
    dsb->write_member = 0;
    dsb->pages_per_member = 0;
    dsb_count_store(&dsb->valid_pages, 0);
    dsb_count_store(&dsb->invalid_pages, 0);
    dsb_count_store(&dsb->pending_writes, 0);
    dsb->seal_requested = false;
    dsb->erase_count_min = 0;
    dsb->erase_count_max = 0;
    dsb->last_write_ts = 0;
}

static void dsb_clear_member_owner(struct ftl_dsb_member *member)
{
    if (!member || !member->block) {
        return;
    }

    member->block->dsb_id = 0;
    member->block->dsb_member = 0;
}

static void dsb_deactivate_member(struct ftl_dsb_member *member)
{
    if (!member) {
        return;
    }

    dsb_clear_member_owner(member);
    member->block = NULL;
    member->active = false;
}

static struct ftl_data_superblock *dsb_find_by_id(struct ftl_dsb_mgr *mgr,
                                                  u64 id)
{
    u64 i;

    if (!mgr || id == 0) {
        return NULL;
    }

    for (i = 0; i < mgr->group_count; i++) {
        if (mgr->groups[i].id == id) {
            return &mgr->groups[i];
        }
    }

    return NULL;
}

int dsb_mgr_init(struct ftl_dsb_mgr *mgr, struct ftl_config *cfg,
                 struct block_mgr *block_mgr)
{
    u64 max_groups;
    u64 i;
    u64 lane_count;
    int ret;

    if (!mgr || !cfg || !block_mgr ||
        cfg->channel_count == 0 ||
        cfg->chips_per_channel == 0 ||
        cfg->dies_per_chip == 0 ||
        cfg->planes_per_die == 0 ||
        cfg->pages_per_block == 0) {
        return HFSSS_ERR_INVAL;
    }

    memset(mgr, 0, sizeof(*mgr));
    ret = mutex_init(&mgr->lock);
    if (ret != HFSSS_OK) {
        return ret;
    }

    lane_count = (u64)cfg->channel_count * cfg->chips_per_channel *
                 cfg->dies_per_chip * cfg->planes_per_die;
    mgr->target_width = dsb_min_u32(FTL_DSB_MAX_MEMBERS, (u32)lane_count);
    mgr->min_width = mgr->target_width < 8 ? mgr->target_width : 8;
    mgr->parity_width = 0;
    mgr->pages_per_member = cfg->pages_per_block;
    mgr->enabled = true;
    mgr->block_mgr = block_mgr;
    mgr->next_group_id = 1;

    if (mgr->target_width == 0 || mgr->min_width == 0) {
        mutex_cleanup(&mgr->lock);
        memset(mgr, 0, sizeof(*mgr));
        return HFSSS_ERR_INVAL;
    }

    max_groups = block_mgr->total_blocks / mgr->min_width;
    if (max_groups == 0) {
        mutex_cleanup(&mgr->lock);
        memset(mgr, 0, sizeof(*mgr));
        return HFSSS_ERR_NOSPC;
    }

    mgr->groups = (struct ftl_data_superblock *)calloc(max_groups,
                                                       sizeof(*mgr->groups));
    if (!mgr->groups) {
        mutex_cleanup(&mgr->lock);
        memset(mgr, 0, sizeof(*mgr));
        return HFSSS_ERR_NOMEM;
    }

    mgr->group_count = max_groups;
    for (i = 0; i < max_groups; i++) {
        mgr->groups[i].state = FTL_DSB_FREE;
        dsb_list_add_head(&mgr->free_list, &mgr->groups[i]);
    }

    return HFSSS_OK;
}

void dsb_mgr_cleanup(struct ftl_dsb_mgr *mgr)
{
    if (!mgr) {
        return;
    }

    mutex_lock(&mgr->lock, 0);
    free(mgr->groups);
    mgr->groups = NULL;
    mutex_unlock(&mgr->lock);
    mutex_cleanup(&mgr->lock);
    memset(mgr, 0, sizeof(*mgr));
}

struct ftl_data_superblock *dsb_alloc_open(struct ftl_dsb_mgr *mgr)
{
    struct ftl_data_superblock *dsb;
    struct block_mgr *blocks;
    u32 member_idx = 0;
    u32 ch;
    u32 chip;
    u32 die;
    u32 plane;

    if (!mgr || !mgr->enabled || !mgr->block_mgr) {
        return NULL;
    }

    mutex_lock(&mgr->lock, 0);
    dsb = mgr->free_list;
    if (!dsb) {
        mutex_unlock(&mgr->lock);
        return NULL;
    }
    dsb_list_remove(&mgr->free_list, dsb);
    dsb_reset_group(dsb);
    dsb->id = mgr->next_group_id++;
    dsb->state = FTL_DSB_OPEN;
    dsb->pages_per_member = mgr->pages_per_member;
    blocks = mgr->block_mgr;
    mutex_unlock(&mgr->lock);

    for (ch = 0; ch < blocks->channel_count; ch++) {
        for (chip = 0; chip < blocks->chips_per_channel; chip++) {
            for (die = 0; die < blocks->dies_per_chip; die++) {
                for (plane = 0; plane < blocks->planes_per_die; plane++) {
                    struct block_desc *block;
                    struct ftl_dsb_member *member;

                    if (member_idx >= mgr->target_width) {
                        goto allocated;
                    }

                    block = block_alloc_for_lane(blocks, ch, chip, die, plane);
                    if (!block) {
                        continue;
                    }

                    member = &dsb->members[member_idx];
                    member->block = block;
                    member->lane_id = dsb_lane_id(mgr, ch, chip, die, plane);
                    member->channel = ch;
                    member->chip = chip;
                    member->die = die;
                    member->plane = plane;
                    member->active = true;
                    member->parity = false;
                    block->dsb_id = dsb->id;
                    block->dsb_member = member_idx;
                    member_idx++;
                }
            }
        }
    }

allocated:
    if (member_idx < mgr->min_width) {
        u32 i;

        for (i = 0; i < member_idx; i++) {
            dsb_clear_member_owner(&dsb->members[i]);
            block_free(blocks, dsb->members[i].block);
        }

        mutex_lock(&mgr->lock, 0);
        dsb_reset_group(dsb);
        dsb->id = 0;
        dsb->state = FTL_DSB_FREE;
        dsb_list_add_head(&mgr->free_list, dsb);
        mutex_unlock(&mgr->lock);
        return NULL;
    }

    dsb->member_count = member_idx;
    dsb->data_member_count = member_idx;
    dsb->parity_member_count = 0;
    dsb->pages_per_member = mgr->pages_per_member;

    mutex_lock(&mgr->lock, 0);
    dsb_list_add_head(&mgr->open_list, dsb);
    mutex_unlock(&mgr->lock);

    return dsb;
}

static bool dsb_can_accept_write(const struct ftl_data_superblock *dsb)
{
    return dsb &&
           dsb->state == FTL_DSB_OPEN &&
           !dsb->seal_requested &&
           dsb->data_member_count > 0 &&
           dsb->write_row < dsb->pages_per_member;
}

static int dsb_close_if_drained(struct ftl_dsb_mgr *mgr,
                                struct ftl_data_superblock **open_dsb,
                                struct ftl_data_superblock *dsb)
{
    if (!mgr || !dsb) {
        return HFSSS_ERR_INVAL;
    }

    if (dsb_count_load(&dsb->pending_writes) > 0) {
        return HFSSS_OK;
    }

    if (open_dsb && *open_dsb == dsb && !dsb_can_accept_write(dsb)) {
        *open_dsb = NULL;
    }

    if (dsb->state == FTL_DSB_OPEN &&
        (dsb->seal_requested || !dsb_can_accept_write(dsb))) {
        return dsb_close(mgr, dsb);
    }

    return HFSSS_OK;
}

static union ppn dsb_member_ppn(const struct ftl_dsb_member *member, u32 page)
{
    union ppn ppn;

    ppn.raw = 0;
    if (!member || !member->block) {
        return ppn;
    }

    ppn.bits.channel = member->channel;
    ppn.bits.chip = member->chip;
    ppn.bits.die = member->die;
    ppn.bits.plane = member->plane;
    ppn.bits.block = member->block->block_id;
    ppn.bits.page = page;
    return ppn;
}

int dsb_reserve_write(struct ftl_dsb_mgr *mgr,
                      struct ftl_data_superblock **open_dsb,
                      struct ftl_dsb_write_target *target)
{
    if (!mgr || !open_dsb || !target || !mgr->enabled) {
        return HFSSS_ERR_INVAL;
    }

    memset(target, 0, sizeof(*target));

    for (;;) {
        struct ftl_data_superblock *dsb = *open_dsb;
        struct ftl_dsb_member *member = NULL;
        u32 member_index;
        u32 page;
        u32 attempts;

        if (!dsb_can_accept_write(dsb)) {
            if (dsb && dsb->state == FTL_DSB_OPEN) {
                int ret = dsb_close(mgr, dsb);
                if (ret != HFSSS_OK && ret != HFSSS_ERR_INVAL) {
                    return ret;
                }
                if (*open_dsb == dsb && !dsb_can_accept_write(dsb)) {
                    *open_dsb = NULL;
                }
            }

            dsb = dsb_alloc_open(mgr);
            if (!dsb) {
                return HFSSS_ERR_NOSPC;
            }
            *open_dsb = dsb;
        }

        mutex_lock(&mgr->lock, 0);
        dsb = *open_dsb;
        if (!dsb_can_accept_write(dsb)) {
            mutex_unlock(&mgr->lock);
            continue;
        }

        member_index = dsb->write_member;
        if (member_index >= dsb->data_member_count) {
            member_index = 0;
        }

        for (attempts = 0; attempts < dsb->data_member_count; attempts++) {
            member = &dsb->members[member_index];
            if (member->active && !member->parity && member->block) {
                break;
            }
            member_index++;
            if (member_index >= dsb->data_member_count) {
                member_index = 0;
            }
        }

        if (attempts >= dsb->data_member_count || !member ||
            !member->block) {
            mutex_unlock(&mgr->lock);
            return HFSSS_ERR_NOSPC;
        }

        page = dsb->write_row;
        target->dsb = dsb;
        target->block = member->block;
        target->ppn = dsb_member_ppn(member, page);
        target->member_index = member_index;
        target->page = page;

        member_index++;
        if (member_index >= dsb->data_member_count) {
            member_index = 0;
            dsb->write_row++;
        }
        dsb->write_member = member_index;
        target->close_after_commit = dsb->write_row >= dsb->pages_per_member;
        if (target->close_after_commit) {
            dsb->seal_requested = true;
        }
        dsb_count_inc(&dsb->pending_writes);
        mutex_unlock(&mgr->lock);
        return HFSSS_OK;
    }
}

int dsb_account_write(struct ftl_dsb_mgr *mgr,
                      struct ftl_dsb_write_target *target)
{
    u64 now;

    if (!mgr || !target ||
        !target->dsb || !target->block || !mgr->enabled) {
        return HFSSS_ERR_INVAL;
    }
    if (target->accounted) {
        return HFSSS_OK;
    }

    now = get_time_ns();
    atomic_fetch_add_explicit(&target->block->valid_page_count, 1,
                              memory_order_relaxed);
    target->block->last_write_ts = now;
    target->dsb->last_write_ts = now;
    dsb_count_inc(&target->dsb->valid_pages);
    target->accounted = true;

    return HFSSS_OK;
}

int dsb_publish_write(struct ftl_dsb_mgr *mgr,
                      struct ftl_data_superblock **open_dsb,
                      const struct ftl_dsb_write_target *target)
{
    if (!mgr || !open_dsb || !target ||
        !target->dsb || !target->block || !mgr->enabled ||
        !target->accounted) {
        return HFSSS_ERR_INVAL;
    }

    dsb_count_dec_if_nonzero(&target->dsb->pending_writes);
    if (target->close_after_commit) {
        target->dsb->seal_requested = true;
    }
    if (*open_dsb == target->dsb && !dsb_can_accept_write(target->dsb)) {
        *open_dsb = NULL;
    }

    return dsb_close_if_drained(mgr, open_dsb, target->dsb);
}

int dsb_cancel_write(struct ftl_dsb_mgr *mgr,
                     struct ftl_data_superblock **open_dsb,
                     const struct ftl_dsb_write_target *target)
{
    struct ftl_data_superblock *dsb;
    bool has_pages;
    u64 pending;

    if (!mgr || !open_dsb || !target || !target->dsb || !mgr->enabled) {
        return HFSSS_ERR_INVAL;
    }

    dsb = target->dsb;
    mutex_lock(&mgr->lock, 0);
    if (target->member_index < dsb->member_count &&
        dsb->members[target->member_index].block == target->block &&
        target->block &&
        target->block->state == FTL_BLOCK_BAD) {
        dsb_deactivate_member(&dsb->members[target->member_index]);
    }
    dsb_count_dec_if_nonzero(&dsb->pending_writes);
    pending = dsb_count_load(&dsb->pending_writes);
    mutex_unlock(&mgr->lock);

    if (target->accounted) {
        dsb_mark_ppn_invalid(mgr, target->ppn);
    }

    if (pending > 0) {
        if (!target->accounted || target->close_after_commit) {
            dsb->seal_requested = true;
        }
        return HFSSS_OK;
    }

    if (target->accounted) {
        if (target->close_after_commit || dsb->seal_requested ||
            !dsb_can_accept_write(dsb)) {
            if (*open_dsb == dsb && !dsb_can_accept_write(dsb)) {
                *open_dsb = NULL;
            }
            return dsb_close_if_drained(mgr, open_dsb, dsb);
        }
        return HFSSS_OK;
    }

    if (*open_dsb == dsb) {
        *open_dsb = NULL;
    }

    has_pages = dsb_count_load(&dsb->valid_pages) > 0 ||
                dsb_count_load(&dsb->invalid_pages) > 0;
    if (has_pages) {
        dsb->seal_requested = true;
        if (dsb->state == FTL_DSB_OPEN) {
            return dsb_close(mgr, dsb);
        }
        return HFSSS_OK;
    }

    return dsb_free(mgr, dsb);
}

int dsb_commit_write(struct ftl_dsb_mgr *mgr,
                     struct ftl_data_superblock **open_dsb,
                     const struct ftl_dsb_write_target *target)
{
    struct ftl_dsb_write_target tmp;
    int ret;

    if (!target) {
        return HFSSS_ERR_INVAL;
    }

    tmp = *target;
    ret = dsb_account_write(mgr, &tmp);
    if (ret != HFSSS_OK) {
        return ret;
    }
    return dsb_publish_write(mgr, open_dsb, &tmp);
}

int dsb_abort_write(struct ftl_dsb_mgr *mgr,
                    struct ftl_data_superblock **open_dsb,
                    const struct ftl_dsb_write_target *target)
{
    return dsb_cancel_write(mgr, open_dsb, target);
}

int dsb_close(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb)
{
    u32 i;

    if (!mgr || !dsb) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&mgr->lock, 0);
    if (dsb->state == FTL_DSB_CLOSED) {
        mutex_unlock(&mgr->lock);
        return HFSSS_OK;
    }
    if (dsb->state != FTL_DSB_OPEN) {
        mutex_unlock(&mgr->lock);
        return HFSSS_ERR_INVAL;
    }
    if (dsb_count_load(&dsb->pending_writes) > 0) {
        dsb->seal_requested = true;
        mutex_unlock(&mgr->lock);
        return HFSSS_OK;
    }
    dsb_list_remove(&mgr->open_list, dsb);
    dsb->state = FTL_DSB_CLOSED;
    dsb_list_add_head(&mgr->closed_list, dsb);
    mutex_unlock(&mgr->lock);

    for (i = 0; i < dsb->member_count; i++) {
        if (dsb->members[i].active && dsb->members[i].block &&
            dsb->members[i].block->state == FTL_BLOCK_OPEN) {
            block_mark_closed(mgr->block_mgr, dsb->members[i].block);
        }
    }

    return HFSSS_OK;
}

int dsb_mark_gc(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb)
{
    u32 i;

    if (!mgr || !dsb) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&mgr->lock, 0);
    if (dsb->state == FTL_DSB_GC) {
        mutex_unlock(&mgr->lock);
        return HFSSS_OK;
    }
    if (dsb->state != FTL_DSB_CLOSED) {
        mutex_unlock(&mgr->lock);
        return HFSSS_ERR_INVAL;
    }
    dsb_list_remove(&mgr->closed_list, dsb);
    dsb->state = FTL_DSB_GC;
    dsb_list_add_head(&mgr->gc_list, dsb);
    mutex_unlock(&mgr->lock);

    for (i = 0; i < dsb->member_count; i++) {
        if (dsb->members[i].active && dsb->members[i].block &&
            dsb->members[i].block->state == FTL_BLOCK_CLOSED) {
            block_mark_gc(mgr->block_mgr, dsb->members[i].block);
        }
    }

    return HFSSS_OK;
}

int dsb_unmark_gc(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb)
{
    u32 i;

    if (!mgr || !dsb) {
        return HFSSS_ERR_INVAL;
    }

    mutex_lock(&mgr->lock, 0);
    if (dsb->state == FTL_DSB_CLOSED) {
        mutex_unlock(&mgr->lock);
        return HFSSS_OK;
    }
    if (dsb->state != FTL_DSB_GC) {
        mutex_unlock(&mgr->lock);
        return HFSSS_ERR_INVAL;
    }
    dsb_list_remove(&mgr->gc_list, dsb);
    dsb->state = FTL_DSB_CLOSED;
    dsb_list_add_head(&mgr->closed_list, dsb);
    mutex_unlock(&mgr->lock);

    for (i = 0; i < dsb->member_count; i++) {
        if (dsb->members[i].active && dsb->members[i].block &&
            dsb->members[i].block->state == FTL_BLOCK_GC) {
            block_unmark_gc(mgr->block_mgr, dsb->members[i].block);
        }
    }

    return HFSSS_OK;
}

int dsb_free(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb)
{
    u32 i;

    if (!mgr || !dsb ||
        (dsb->state != FTL_DSB_OPEN &&
         dsb->state != FTL_DSB_CLOSED &&
         dsb->state != FTL_DSB_GC &&
         dsb->state != FTL_DSB_ERASING)) {
        return HFSSS_ERR_INVAL;
    }

    for (i = 0; i < dsb->member_count; i++) {
        if (dsb->members[i].active && dsb->members[i].block) {
            if (dsb->members[i].block->state == FTL_BLOCK_BAD) {
                dsb_deactivate_member(&dsb->members[i]);
                continue;
            }
            dsb_clear_member_owner(&dsb->members[i]);
            block_free(mgr->block_mgr, dsb->members[i].block);
        }
    }

    mutex_lock(&mgr->lock, 0);
    if (dsb->state == FTL_DSB_OPEN) {
        dsb_list_remove(&mgr->open_list, dsb);
    } else if (dsb->state == FTL_DSB_CLOSED) {
        dsb_list_remove(&mgr->closed_list, dsb);
    } else if (dsb->state == FTL_DSB_GC ||
               dsb->state == FTL_DSB_ERASING) {
        dsb_list_remove(&mgr->gc_list, dsb);
    }
    dsb_reset_group(dsb);
    dsb->id = 0;
    dsb->state = FTL_DSB_FREE;
    dsb_list_add_head(&mgr->free_list, dsb);
    mutex_unlock(&mgr->lock);

    return HFSSS_OK;
}

struct ftl_data_superblock *dsb_find_victim(struct ftl_dsb_mgr *mgr,
                                            enum gc_policy policy)
{
    struct ftl_data_superblock *dsb;
    struct ftl_data_superblock *victim = NULL;
    u64 best_score = 0;

    if (!mgr) {
        return NULL;
    }

    mutex_lock(&mgr->lock, 0);
    switch (policy) {
    case GC_POLICY_COST_BENEFIT:
        best_score = U64_MAX;
        for (dsb = mgr->closed_list; dsb != NULL; dsb = dsb->next) {
            u64 valid = dsb_count_load(&dsb->valid_pages);
            u64 erase = dsb->erase_count_min + 1;
            u64 score = (valid + 1) * erase;

            if (dsb_count_load(&dsb->pending_writes) > 0) {
                continue;
            }
            if (!victim || score < best_score) {
                victim = dsb;
                best_score = score;
            }
        }
        break;
    case GC_POLICY_FIFO:
        best_score = U64_MAX;
        for (dsb = mgr->closed_list; dsb != NULL; dsb = dsb->next) {
            if (dsb_count_load(&dsb->pending_writes) > 0) {
                continue;
            }
            if (!victim || dsb->last_write_ts < best_score) {
                victim = dsb;
                best_score = dsb->last_write_ts;
            }
        }
        break;
    case GC_POLICY_GREEDY:
    default:
        for (dsb = mgr->closed_list; dsb != NULL; dsb = dsb->next) {
            u64 valid = dsb_count_load(&dsb->valid_pages);
            u64 invalid = dsb_count_load(&dsb->invalid_pages);
            u64 total = valid + invalid;
            u64 victim_valid = victim ? dsb_count_load(&victim->valid_pages) : 0;
            u64 victim_invalid = victim ? dsb_count_load(&victim->invalid_pages) : 0;
            u64 victim_total = victim_valid + victim_invalid;
            bool better;

            if (dsb_count_load(&dsb->pending_writes) > 0) {
                continue;
            }
            if (!victim) {
                victim = dsb;
                continue;
            }

            better = invalid * (victim_total == 0 ? 1 : victim_total) >
                     victim_invalid * (total == 0 ? 1 : total);
            if (better || (invalid == victim_invalid && invalid > best_score)) {
                victim = dsb;
                best_score = invalid;
            }
        }
        break;
    }
    mutex_unlock(&mgr->lock);

    return victim;
}

int dsb_mark_ppn_invalid(struct ftl_dsb_mgr *mgr, union ppn ppn)
{
    struct block_desc *block;
    struct ftl_data_superblock *dsb;

    if (!mgr || !mgr->block_mgr) {
        return HFSSS_ERR_INVAL;
    }

    block = block_find_by_coords(mgr->block_mgr,
                                 ppn.bits.channel,
                                 ppn.bits.chip,
                                 ppn.bits.die,
                                 ppn.bits.plane,
                                 ppn.bits.block);
    if (!block || block->dsb_id == 0) {
        return HFSSS_ERR_NOENT;
    }

    dsb = dsb_find_by_id(mgr, block->dsb_id);
    if (!dsb) {
        return HFSSS_ERR_NOENT;
    }

    block_mark_page_invalid(mgr->block_mgr,
                            ppn.bits.channel,
                            ppn.bits.chip,
                            ppn.bits.die,
                            ppn.bits.plane,
                            ppn.bits.block);
    dsb_count_dec_if_nonzero(&dsb->valid_pages);
    dsb_count_inc(&dsb->invalid_pages);
    return HFSSS_OK;
}
