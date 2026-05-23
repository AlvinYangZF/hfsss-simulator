#include "ftl/ftl_map.h"

#include <stdlib.h>
#include <string.h>

#define FTL_MAP_PPN_MASK     ((1ULL << 56) - 1)
#define FTL_MAP_STATE_SHIFT  56
#define FTL_MAP_STATE_MASK   0x3ULL
#define FTL_MAP_GEN_SHIFT    58
#define FTL_MAP_GEN_MASK     0x3FULL

static u64 ftl_map_next_pow2(u64 value)
{
    u64 n = 1;

    while (n < value && n < (1ULL << 63)) {
        n <<= 1;
    }
    return n;
}

static u64 ftl_map_encode(union ppn ppn, enum ftl_map_entry_state state,
                          u64 old_raw)
{
    u64 gen = ((old_raw >> FTL_MAP_GEN_SHIFT) + 1) & FTL_MAP_GEN_MASK;
    return (ppn.raw & FTL_MAP_PPN_MASK) |
           ((u64)state << FTL_MAP_STATE_SHIFT) |
           (gen << FTL_MAP_GEN_SHIFT);
}

static enum ftl_map_entry_state ftl_map_raw_state(u64 raw)
{
    return (enum ftl_map_entry_state)
        ((raw >> FTL_MAP_STATE_SHIFT) & FTL_MAP_STATE_MASK);
}

static union ppn ftl_map_raw_ppn(u64 raw)
{
    union ppn ppn;
    ppn.raw = raw & FTL_MAP_PPN_MASK;
    return ppn;
}

static u64 ftl_p2l_hash(const struct ftl_p2l_index *p2l, u64 ppn_raw)
{
    return ppn_raw % p2l->capacity;
}

static int ftl_p2l_insert_locked(struct ftl_p2l_index *p2l,
                                 u64 ppn_raw, u64 lba)
{
    u64 first_tombstone = p2l->capacity;
    u64 start = ftl_p2l_hash(p2l, ppn_raw);

    for (u64 probe = 0; probe < p2l->capacity; probe++) {
        u64 idx = (start + probe) % p2l->capacity;
        struct ftl_p2l_entry *entry = &p2l->entries[idx];

        if (entry->state == FTL_P2L_VALID) {
            if (entry->ppn_raw == ppn_raw) {
                entry->lba = lba;
                return HFSSS_OK;
            }
            continue;
        }

        if (entry->state == FTL_P2L_TOMBSTONE) {
            if (first_tombstone == p2l->capacity)
                first_tombstone = idx;
            continue;
        }

        if (first_tombstone != p2l->capacity) {
            entry = &p2l->entries[first_tombstone];
            p2l->tombstones--;
        } else {
            p2l->used++;
        }
        entry->ppn_raw = ppn_raw;
        entry->lba = lba;
        entry->state = FTL_P2L_VALID;
        return HFSSS_OK;
    }

    if (first_tombstone != p2l->capacity) {
        struct ftl_p2l_entry *entry = &p2l->entries[first_tombstone];
        entry->ppn_raw = ppn_raw;
        entry->lba = lba;
        entry->state = FTL_P2L_VALID;
        p2l->tombstones--;
        return HFSSS_OK;
    }

    return HFSSS_ERR_NOSPC;
}

static int ftl_p2l_remove_locked(struct ftl_p2l_index *p2l,
                                 u64 ppn_raw)
{
    u64 start = ftl_p2l_hash(p2l, ppn_raw);

    for (u64 probe = 0; probe < p2l->capacity; probe++) {
        u64 idx = (start + probe) % p2l->capacity;
        struct ftl_p2l_entry *entry = &p2l->entries[idx];

        if (entry->state == FTL_P2L_EMPTY)
            return HFSSS_ERR_NOENT;
        if (entry->state == FTL_P2L_VALID && entry->ppn_raw == ppn_raw) {
            entry->state = FTL_P2L_TOMBSTONE;
            entry->ppn_raw = 0;
            entry->lba = 0;
            p2l->used--;
            p2l->tombstones++;
            return HFSSS_OK;
        }
    }

    return HFSSS_ERR_NOENT;
}

static int ftl_p2l_lookup_locked(struct ftl_p2l_index *p2l,
                                 u64 ppn_raw, u64 *lba_out)
{
    u64 start = ftl_p2l_hash(p2l, ppn_raw);

    for (u64 probe = 0; probe < p2l->capacity; probe++) {
        u64 idx = (start + probe) % p2l->capacity;
        struct ftl_p2l_entry *entry = &p2l->entries[idx];

        if (entry->state == FTL_P2L_EMPTY)
            return HFSSS_ERR_NOENT;
        if (entry->state == FTL_P2L_VALID && entry->ppn_raw == ppn_raw) {
            *lba_out = entry->lba;
            return HFSSS_OK;
        }
    }

    return HFSSS_ERR_NOENT;
}

static int ftl_map_get_or_alloc_page(struct ftl_map_ctx *map, u64 page_id,
                                     struct ftl_map_page **page_out)
{
    struct ftl_map_page *page;

    page = atomic_load_explicit(&map->pages[page_id], memory_order_acquire);
    if (page) {
        *page_out = page;
        return HFSSS_OK;
    }

    page = (struct ftl_map_page *)calloc(1, sizeof(*page));
    if (!page)
        return HFSSS_ERR_NOMEM;

    struct ftl_map_page *expected = NULL;
    if (!atomic_compare_exchange_strong_explicit(&map->pages[page_id],
                                                 &expected, page,
                                                 memory_order_release,
                                                 memory_order_acquire)) {
        free(page);
        page = expected;
    }

    *page_out = page;
    return HFSSS_OK;
}

int ftl_map_init(struct ftl_map_ctx *map, u64 total_lbas)
{
    u64 p2l_capacity;
    int ret;

    if (!map || total_lbas == 0)
        return HFSSS_ERR_INVAL;

    memset(map, 0, sizeof(*map));
    map->total_lbas = total_lbas;
    map->entries_per_page = FTL_MAP_ENTRIES_PER_PAGE;
    map->page_count = (total_lbas + FTL_MAP_ENTRIES_PER_PAGE - 1) /
                      FTL_MAP_ENTRIES_PER_PAGE;

    map->pages = calloc(map->page_count, sizeof(*map->pages));
    if (!map->pages)
        return HFSSS_ERR_NOMEM;

    p2l_capacity = ftl_map_next_pow2(total_lbas * 2);
    if (p2l_capacity < 16)
        p2l_capacity = 16;
    map->p2l.entries = calloc(p2l_capacity, sizeof(*map->p2l.entries));
    if (!map->p2l.entries) {
        free(map->pages);
        memset(map, 0, sizeof(*map));
        return HFSSS_ERR_NOMEM;
    }
    map->p2l.capacity = p2l_capacity;
    ret = mutex_init(&map->p2l.lock);
    if (ret != HFSSS_OK) {
        free(map->p2l.entries);
        free(map->pages);
        memset(map, 0, sizeof(*map));
        return ret;
    }

    map->initialized = true;
    return HFSSS_OK;
}

void ftl_map_cleanup(struct ftl_map_ctx *map)
{
    if (!map || !map->initialized)
        return;

    for (u64 i = 0; i < map->page_count; i++) {
        struct ftl_map_page *page =
            atomic_load_explicit(&map->pages[i], memory_order_acquire);
        free(page);
    }
    free(map->pages);
    free(map->p2l.entries);
    mutex_cleanup(&map->p2l.lock);
    memset(map, 0, sizeof(*map));
}

int ftl_map_lookup(struct ftl_map_ctx *map, u64 lba, union ppn *ppn_out)
{
    u64 page_id;
    u64 offset;
    u64 raw;
    struct ftl_map_page *page;

    if (!map || !map->initialized || !ppn_out)
        return HFSSS_ERR_INVAL;
    if (lba >= map->total_lbas)
        return HFSSS_ERR_INVAL;

    page_id = lba / map->entries_per_page;
    offset = lba % map->entries_per_page;
    page = atomic_load_explicit(&map->pages[page_id], memory_order_acquire);
    if (!page)
        return HFSSS_ERR_NOENT;

    raw = atomic_load_explicit(&page->entries[offset].raw,
                               memory_order_acquire);
    if (ftl_map_raw_state(raw) != FTL_MAP_PRESENT)
        return HFSSS_ERR_NOENT;

    *ppn_out = ftl_map_raw_ppn(raw);
    return HFSSS_OK;
}

int ftl_map_update(struct ftl_map_ctx *map, u64 lba,
                   union ppn new_ppn, union ppn *old_ppn_out)
{
    u64 page_id;
    u64 offset;
    u64 old_raw;
    u64 new_raw;
    struct ftl_map_page *page;
    enum ftl_map_entry_state old_state;
    int ret;

    if (old_ppn_out)
        old_ppn_out->raw = 0;
    if (!map || !map->initialized)
        return HFSSS_ERR_INVAL;
    if (lba >= map->total_lbas)
        return HFSSS_ERR_INVAL;

    page_id = lba / map->entries_per_page;
    offset = lba % map->entries_per_page;
    ret = ftl_map_get_or_alloc_page(map, page_id, &page);
    if (ret != HFSSS_OK)
        return ret;

    mutex_lock(&map->p2l.lock, 0);
    old_raw = atomic_load_explicit(&page->entries[offset].raw,
                                   memory_order_acquire);
    old_state = ftl_map_raw_state(old_raw);
    if (old_state == FTL_MAP_PRESENT && old_ppn_out)
        *old_ppn_out = ftl_map_raw_ppn(old_raw);

    if (old_state == FTL_MAP_PRESENT)
        (void)ftl_p2l_remove_locked(&map->p2l,
                                    ftl_map_raw_ppn(old_raw).raw);
    ret = ftl_p2l_insert_locked(&map->p2l, new_ppn.raw, lba);
    if (ret != HFSSS_OK) {
        if (old_state == FTL_MAP_PRESENT)
            (void)ftl_p2l_insert_locked(&map->p2l,
                                        ftl_map_raw_ppn(old_raw).raw, lba);
        mutex_unlock(&map->p2l.lock);
        return ret;
    }

    new_raw = ftl_map_encode(new_ppn, FTL_MAP_PRESENT, old_raw);
    atomic_store_explicit(&page->entries[offset].raw, new_raw,
                          memory_order_release);
    if (old_state != FTL_MAP_PRESENT)
        atomic_fetch_add_explicit(&page->live_count, 1, memory_order_relaxed);
    mutex_unlock(&map->p2l.lock);

    return HFSSS_OK;
}

int ftl_map_trim(struct ftl_map_ctx *map, u64 lba,
                 union ppn *old_ppn_out)
{
    u64 page_id;
    u64 offset;
    u64 old_raw;
    u64 new_raw;
    struct ftl_map_page *page;

    if (old_ppn_out)
        old_ppn_out->raw = 0;
    if (!map || !map->initialized)
        return HFSSS_ERR_INVAL;
    if (lba >= map->total_lbas)
        return HFSSS_ERR_INVAL;

    page_id = lba / map->entries_per_page;
    offset = lba % map->entries_per_page;
    page = atomic_load_explicit(&map->pages[page_id], memory_order_acquire);
    if (!page)
        return HFSSS_ERR_NOENT;

    mutex_lock(&map->p2l.lock, 0);
    old_raw = atomic_load_explicit(&page->entries[offset].raw,
                                   memory_order_acquire);
    if (ftl_map_raw_state(old_raw) != FTL_MAP_PRESENT) {
        mutex_unlock(&map->p2l.lock);
        return HFSSS_ERR_NOENT;
    }

    if (old_ppn_out)
        *old_ppn_out = ftl_map_raw_ppn(old_raw);

    (void)ftl_p2l_remove_locked(&map->p2l, ftl_map_raw_ppn(old_raw).raw);

    union ppn zero;
    zero.raw = 0;
    new_raw = ftl_map_encode(zero, FTL_MAP_TRIMMED, old_raw);
    atomic_store_explicit(&page->entries[offset].raw, new_raw,
                          memory_order_release);
    atomic_fetch_sub_explicit(&page->live_count, 1, memory_order_relaxed);
    mutex_unlock(&map->p2l.lock);
    return HFSSS_OK;
}

int ftl_map_update_if_equal(struct ftl_map_ctx *map, u64 lba,
                            union ppn expected_old, union ppn new_ppn,
                            bool *updated_out)
{
    u64 page_id;
    u64 offset;
    u64 old_raw;
    u64 new_raw;
    struct ftl_map_page *page;
    int ret;

    if (updated_out)
        *updated_out = false;
    if (!map || !map->initialized)
        return HFSSS_ERR_INVAL;
    if (lba >= map->total_lbas)
        return HFSSS_ERR_INVAL;

    page_id = lba / map->entries_per_page;
    offset = lba % map->entries_per_page;
    page = atomic_load_explicit(&map->pages[page_id], memory_order_acquire);
    if (!page)
        return HFSSS_OK;

    mutex_lock(&map->p2l.lock, 0);
    old_raw = atomic_load_explicit(&page->entries[offset].raw,
                                   memory_order_acquire);
    if (ftl_map_raw_state(old_raw) != FTL_MAP_PRESENT ||
        ftl_map_raw_ppn(old_raw).raw != expected_old.raw) {
        mutex_unlock(&map->p2l.lock);
        return HFSSS_OK;
    }

    (void)ftl_p2l_remove_locked(&map->p2l, expected_old.raw);
    ret = ftl_p2l_insert_locked(&map->p2l, new_ppn.raw, lba);
    if (ret != HFSSS_OK) {
        (void)ftl_p2l_insert_locked(&map->p2l, expected_old.raw, lba);
        mutex_unlock(&map->p2l.lock);
        return ret;
    }

    new_raw = ftl_map_encode(new_ppn, FTL_MAP_PRESENT, old_raw);
    atomic_store_explicit(&page->entries[offset].raw, new_raw,
                          memory_order_release);
    mutex_unlock(&map->p2l.lock);
    if (updated_out)
        *updated_out = true;
    return HFSSS_OK;
}

int ftl_map_reverse_lookup(struct ftl_map_ctx *map, union ppn ppn,
                           u64 *lba_out)
{
    int ret;

    if (!map || !map->initialized || !lba_out)
        return HFSSS_ERR_INVAL;

    mutex_lock(&map->p2l.lock, 0);
    ret = ftl_p2l_lookup_locked(&map->p2l, ppn.raw, lba_out);
    mutex_unlock(&map->p2l.lock);
    return ret;
}

u64 ftl_map_valid_count(struct ftl_map_ctx *map)
{
    u64 total = 0;

    if (!map || !map->initialized)
        return 0;

    for (u64 i = 0; i < map->page_count; i++) {
        struct ftl_map_page *page =
            atomic_load_explicit(&map->pages[i], memory_order_acquire);
        if (page) {
            total += atomic_load_explicit(&page->live_count,
                                          memory_order_relaxed);
        }
    }

    return total;
}
