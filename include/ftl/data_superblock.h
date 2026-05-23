#ifndef __HFSSS_DATA_SUPERBLOCK_H
#define __HFSSS_DATA_SUPERBLOCK_H

#include <stdatomic.h>

#include "common/common.h"
#include "common/mutex.h"
#include "ftl/block.h"
#include "ftl/gc.h"
#include "ftl/mapping.h"

#define FTL_DSB_MAX_MEMBERS 64

struct ftl_config;
struct ftl_backend_sched;

enum ftl_dsb_state {
    FTL_DSB_FREE = 0,
    FTL_DSB_OPEN = 1,
    FTL_DSB_CLOSED = 2,
    FTL_DSB_GC = 3,
    FTL_DSB_ERASING = 4,
    FTL_DSB_RETIRED = 5,
};

struct ftl_dsb_member {
    struct block_desc *block;
    u32 lane_id;
    u32 channel;
    u32 chip;
    u32 die;
    u32 plane;
    bool active;
    bool parity;
};

struct ftl_data_superblock {
    u64 id;
    enum ftl_dsb_state state;
    struct ftl_dsb_member members[FTL_DSB_MAX_MEMBERS];
    u32 member_count;
    u32 data_member_count;
    u32 parity_member_count;
    u32 write_row;
    u32 write_member;
    u32 pages_per_member;
    _Atomic u64 valid_pages;
    _Atomic u64 invalid_pages;
    _Atomic u64 pending_writes;
    bool seal_requested;
    u64 erase_count_min;
    u64 erase_count_max;
    u64 last_write_ts;
    struct ftl_data_superblock *next;
    struct ftl_data_superblock *prev;
};

struct ftl_dsb_write_target {
    struct ftl_data_superblock *dsb;
    struct block_desc *block;
    union ppn ppn;
    u32 member_index;
    u32 page;
    bool close_after_commit;
    bool accounted;
};

struct ftl_dsb_mgr {
    struct ftl_data_superblock *groups;
    u64 group_count;
    u64 next_group_id;

    struct ftl_data_superblock *free_list;
    struct ftl_data_superblock *open_list;
    struct ftl_data_superblock *closed_list;
    struct ftl_data_superblock *gc_list;

    u32 target_width;
    u32 min_width;
    u32 parity_width;
    u32 pages_per_member;
    bool enabled;
    struct ftl_backend_sched *backend_sched;
    struct block_mgr *block_mgr;

    struct mutex lock;
};

int dsb_mgr_init(struct ftl_dsb_mgr *mgr, struct ftl_config *cfg,
                 struct block_mgr *block_mgr);
void dsb_mgr_cleanup(struct ftl_dsb_mgr *mgr);
struct ftl_data_superblock *dsb_alloc_open(struct ftl_dsb_mgr *mgr);
int dsb_reserve_write(struct ftl_dsb_mgr *mgr,
                      struct ftl_data_superblock **open_dsb,
                      struct ftl_dsb_write_target *target);
int dsb_account_write(struct ftl_dsb_mgr *mgr,
                      struct ftl_dsb_write_target *target);
int dsb_publish_write(struct ftl_dsb_mgr *mgr,
                      struct ftl_data_superblock **open_dsb,
                      const struct ftl_dsb_write_target *target);
int dsb_cancel_write(struct ftl_dsb_mgr *mgr,
                     struct ftl_data_superblock **open_dsb,
                     const struct ftl_dsb_write_target *target);
int dsb_commit_write(struct ftl_dsb_mgr *mgr,
                     struct ftl_data_superblock **open_dsb,
                     const struct ftl_dsb_write_target *target);
int dsb_abort_write(struct ftl_dsb_mgr *mgr,
                    struct ftl_data_superblock **open_dsb,
                    const struct ftl_dsb_write_target *target);
int dsb_close(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb);
int dsb_mark_gc(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb);
int dsb_unmark_gc(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb);
int dsb_free(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb);
struct ftl_data_superblock *dsb_find_victim(struct ftl_dsb_mgr *mgr,
                                            enum gc_policy policy);
int dsb_mark_ppn_invalid(struct ftl_dsb_mgr *mgr, union ppn ppn);

#endif /* __HFSSS_DATA_SUPERBLOCK_H */
