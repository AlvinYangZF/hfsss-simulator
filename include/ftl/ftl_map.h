#ifndef __HFSSS_FTL_MAP_H
#define __HFSSS_FTL_MAP_H

#include <stdatomic.h>

#include "common/common.h"
#include "common/mutex.h"
#include "ftl/mapping.h"

#define FTL_MAP_ENTRIES_PER_PAGE 512

enum ftl_map_entry_state {
    FTL_MAP_EMPTY   = 0,
    FTL_MAP_PRESENT = 1,
    FTL_MAP_TRIMMED = 2,
};

enum ftl_p2l_entry_state {
    FTL_P2L_EMPTY = 0,
    FTL_P2L_VALID = 1,
    FTL_P2L_TOMBSTONE = 2,
};

struct ftl_map_entry {
    _Atomic u64 raw;
};

struct ftl_map_page {
    _Atomic u32 live_count;
    struct ftl_map_entry entries[FTL_MAP_ENTRIES_PER_PAGE];
};

struct ftl_p2l_entry {
    u64 ppn_raw;
    u64 lba;
    enum ftl_p2l_entry_state state;
};

struct ftl_p2l_index {
    struct ftl_p2l_entry *entries;
    u64 capacity;
    u64 used;
    u64 tombstones;
    struct mutex lock;
};

struct ftl_map_ctx {
    u64 total_lbas;
    u32 entries_per_page;
    u64 page_count;
    _Atomic(struct ftl_map_page *) *pages;
    struct ftl_p2l_index p2l;
    bool initialized;
};

int  ftl_map_init(struct ftl_map_ctx *map, u64 total_lbas);
void ftl_map_cleanup(struct ftl_map_ctx *map);
int  ftl_map_lookup(struct ftl_map_ctx *map, u64 lba, union ppn *ppn_out);
int  ftl_map_update(struct ftl_map_ctx *map, u64 lba,
                    union ppn new_ppn, union ppn *old_ppn_out);
int  ftl_map_trim(struct ftl_map_ctx *map, u64 lba,
                  union ppn *old_ppn_out);
int  ftl_map_update_if_equal(struct ftl_map_ctx *map, u64 lba,
                             union ppn expected_old, union ppn new_ppn,
                             bool *updated_out);
int  ftl_map_reverse_lookup(struct ftl_map_ctx *map, union ppn ppn,
                            u64 *lba_out);
u64  ftl_map_valid_count(struct ftl_map_ctx *map);

#endif /* __HFSSS_FTL_MAP_H */
