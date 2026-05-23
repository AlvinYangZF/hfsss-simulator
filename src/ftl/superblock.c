#include "ftl/superblock.h"
#include "ftl/ftl.h"
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Internal helpers                                                    */
/* ------------------------------------------------------------------ */

static int sb_write_page(struct superblock_ctx *sb, u32 block_idx, u32 page,
                         const void *data)
{
    struct sb_block_loc *loc = &sb->blocks[block_idx];
    return hal_nand_program_sync(sb->hal, loc->channel, loc->chip,
                                 loc->die, loc->plane, loc->block_id,
                                 page, data, NULL);
}

static int sb_read_page(struct superblock_ctx *sb, u32 block_idx, u32 page,
                        void *data)
{
    struct sb_block_loc *loc = &sb->blocks[block_idx];
    return hal_nand_read_sync(sb->hal, loc->channel, loc->chip,
                              loc->die, loc->plane, loc->block_id,
                              page, data, NULL);
}

static int sb_erase_block(struct superblock_ctx *sb, u32 block_idx)
{
    struct sb_block_loc *loc = &sb->blocks[block_idx];
    return hal_nand_erase_sync(sb->hal, loc->channel, loc->chip,
                               loc->die, loc->plane, loc->block_id);
}

/* Advance to the next superblock page; erase the next block when needed. */
static int sb_advance_page(struct superblock_ctx *sb)
{
    sb->current_page++;
    if (sb->current_page >= sb->pages_per_block) {
        sb->active_block_idx = (sb->active_block_idx + 1) % sb->block_count;
        sb->current_page = 0;
        return sb_erase_block(sb, sb->active_block_idx);
    }
    return HFSSS_OK;
}

/* Linked-list helpers mirroring the pattern in block.c */
static void sb_list_add_head(struct block_desc **list, struct block_desc *block)
{
    if (!list || !block) {
        return;
    }
    block->next = *list;
    block->prev = NULL;
    if (*list) {
        (*list)->prev = block;
    }
    *list = block;
}

static struct block_free_shard *sb_get_free_shard(struct block_mgr *mgr,
                                                  u32 channel, u32 plane)
{
    u32 idx;

    if (!mgr || !mgr->free_shards) {
        return NULL;
    }
    if (channel >= mgr->channel_count || plane >= mgr->planes_per_die) {
        return NULL;
    }

    idx = channel * mgr->planes_per_die + plane;
    if (idx >= mgr->free_shard_count) {
        return NULL;
    }

    return &mgr->free_shards[idx];
}

/* Rebuild free / open / closed lists from block state after recovery. */
static void sb_rebuild_block_lists(struct block_mgr *mgr)
{
    u64 i;
    u32 shard_idx;

    mgr->free_list   = NULL;
    mgr->open_list   = NULL;
    mgr->closed_list = NULL;
    atomic_store_explicit(&mgr->free_blocks, 0, memory_order_relaxed);
    atomic_store_explicit(&mgr->open_blocks, 0, memory_order_relaxed);
    atomic_store_explicit(&mgr->closed_blocks, 0, memory_order_relaxed);
    for (shard_idx = 0; shard_idx < mgr->free_shard_count; shard_idx++) {
        mgr->free_shards[shard_idx].free_list = NULL;
        atomic_store_explicit(&mgr->free_shards[shard_idx].free_blocks,
                              0, memory_order_relaxed);
    }

    for (i = 0; i < mgr->total_blocks; i++) {
        struct block_desc *bd = &mgr->blocks[i];
        bd->next = NULL;
        bd->prev = NULL;

        switch (bd->state) {
        case FTL_BLOCK_FREE:
        {
            struct block_free_shard *shard =
                sb_get_free_shard(mgr, bd->channel, bd->plane);
            if (!shard) {
                continue;
            }
            sb_list_add_head(&shard->free_list, bd);
            atomic_fetch_add_explicit(&shard->free_blocks, 1,
                                      memory_order_relaxed);
            atomic_fetch_add_explicit(&mgr->free_blocks, 1, memory_order_relaxed);
            break;
        }
        case FTL_BLOCK_OPEN:
            sb_list_add_head(&mgr->open_list, bd);
            atomic_fetch_add_explicit(&mgr->open_blocks, 1, memory_order_relaxed);
            break;
        case FTL_BLOCK_CLOSED:
            sb_list_add_head(&mgr->closed_list, bd);
            atomic_fetch_add_explicit(&mgr->closed_blocks, 1, memory_order_relaxed);
            break;
        default:
            /* RESERVED, BAD, GC — not on any list */
            break;
        }
    }
}

static void sb_dsb_list_add_head(struct ftl_data_superblock **list,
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

static void sb_dsb_list_remove(struct ftl_data_superblock **list,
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

static void sb_dsb_reset_group(struct ftl_data_superblock *dsb)
{
    if (!dsb) {
        return;
    }

    memset(dsb->members, 0, sizeof(dsb->members));
    dsb->member_count = 0;
    dsb->data_member_count = 0;
    dsb->parity_member_count = 0;
    dsb->write_row = 0;
    dsb->write_member = 0;
    dsb->pages_per_member = 0;
    atomic_store_explicit(&dsb->valid_pages, 0, memory_order_relaxed);
    atomic_store_explicit(&dsb->invalid_pages, 0, memory_order_relaxed);
    atomic_store_explicit(&dsb->pending_writes, 0, memory_order_relaxed);
    dsb->seal_requested = false;
    dsb->erase_count_min = 0;
    dsb->erase_count_max = 0;
    dsb->last_write_ts = 0;
    dsb->next = NULL;
    dsb->prev = NULL;
}

static bool sb_dsb_should_checkpoint(const struct ftl_data_superblock *dsb)
{
    return dsb && dsb->id != 0 && dsb->state != FTL_DSB_FREE;
}

static u64 sb_dsb_record_count(const struct ftl_dsb_mgr *mgr)
{
    u64 i;
    u64 count = 0;

    if (!mgr || !mgr->enabled || !mgr->groups) {
        return 0;
    }

    for (i = 0; i < mgr->group_count; i++) {
        if (sb_dsb_should_checkpoint(&mgr->groups[i])) {
            count++;
        }
    }

    return count;
}

static u64 sb_dsb_serialized_bytes(const struct ftl_dsb_mgr *mgr)
{
    u64 i;
    u64 bytes = 0;

    if (!mgr || !mgr->groups) {
        return 0;
    }

    for (i = 0; i < mgr->group_count; i++) {
        const struct ftl_data_superblock *dsb = &mgr->groups[i];
        if (!sb_dsb_should_checkpoint(dsb)) {
            continue;
        }
        bytes += sizeof(struct dsb_ckpt_record);
        bytes += (u64)dsb->member_count * sizeof(struct dsb_member_ckpt_record);
    }

    return bytes;
}

static int sb_dsb_fill_buffer(struct ftl_dsb_mgr *mgr, u8 *buf, u64 buf_len)
{
    u64 i;
    u64 off = 0;

    if (!mgr || !buf) {
        return HFSSS_ERR_INVAL;
    }

    for (i = 0; i < mgr->group_count; i++) {
        struct ftl_data_superblock *dsb = &mgr->groups[i];
        struct dsb_ckpt_record rec;
        u32 member_idx;

        if (!sb_dsb_should_checkpoint(dsb)) {
            continue;
        }
        if (off + sizeof(rec) > buf_len) {
            return HFSSS_ERR_NOSPC;
        }

        memset(&rec, 0, sizeof(rec));
        rec.id = dsb->id;
        rec.state = (u32)dsb->state;
        rec.member_count = dsb->member_count;
        rec.data_member_count = dsb->data_member_count;
        rec.parity_member_count = dsb->parity_member_count;
        rec.write_row = dsb->write_row;
        rec.write_member = dsb->write_member;
        rec.pages_per_member = dsb->pages_per_member;
        rec.valid_pages = atomic_load_explicit(&dsb->valid_pages,
                                               memory_order_relaxed);
        rec.invalid_pages = atomic_load_explicit(&dsb->invalid_pages,
                                                 memory_order_relaxed);
        rec.erase_count_min = dsb->erase_count_min;
        rec.erase_count_max = dsb->erase_count_max;
        rec.last_write_ts = dsb->last_write_ts;
        memcpy(buf + off, &rec, sizeof(rec));
        off += sizeof(rec);

        for (member_idx = 0; member_idx < dsb->member_count; member_idx++) {
            struct ftl_dsb_member *member = &dsb->members[member_idx];
            struct dsb_member_ckpt_record mrec;

            if (off + sizeof(mrec) > buf_len) {
                return HFSSS_ERR_NOSPC;
            }

            memset(&mrec, 0, sizeof(mrec));
            mrec.dsb_id = dsb->id;
            mrec.member_index = member_idx;
            mrec.lane_id = member->lane_id;
            mrec.channel = member->channel;
            mrec.chip = member->chip;
            mrec.die = member->die;
            mrec.plane = member->plane;
            mrec.block_id = member->block ? member->block->block_id : 0;
            mrec.active = member->active ? 1U : 0U;
            mrec.parity = member->parity ? 1U : 0U;
            memcpy(buf + off, &mrec, sizeof(mrec));
            off += sizeof(mrec);
        }
    }

    return off == buf_len ? HFSSS_OK : HFSSS_ERR_IO;
}

static void sb_dsb_reset_for_recovery(struct ftl_dsb_mgr *mgr)
{
    u64 i;

    if (!mgr || !mgr->groups) {
        return;
    }

    mutex_lock(&mgr->lock, 0);
    mgr->free_list = NULL;
    mgr->open_list = NULL;
    mgr->closed_list = NULL;
    mgr->gc_list = NULL;
    mgr->next_group_id = 1;
    for (i = 0; i < mgr->group_count; i++) {
        struct ftl_data_superblock *dsb = &mgr->groups[i];
        sb_dsb_reset_group(dsb);
        dsb->id = 0;
        dsb->state = FTL_DSB_FREE;
        sb_dsb_list_add_head(&mgr->free_list, dsb);
    }
    mutex_unlock(&mgr->lock);

    if (mgr->block_mgr && mgr->block_mgr->blocks) {
        for (i = 0; i < mgr->block_mgr->total_blocks; i++) {
            struct block_desc *bd = &mgr->block_mgr->blocks[i];
            if (bd->state != FTL_BLOCK_RESERVED && bd->state != FTL_BLOCK_BAD) {
                bd->dsb_id = 0;
                bd->dsb_member = 0;
            }
        }
    }
}

static struct ftl_data_superblock *sb_dsb_find_by_id(struct ftl_dsb_mgr *mgr,
                                                     u64 id)
{
    u64 i;

    if (!mgr || !mgr->groups || id == 0) {
        return NULL;
    }

    for (i = 0; i < mgr->group_count; i++) {
        if (mgr->groups[i].id == id) {
            return &mgr->groups[i];
        }
    }

    return NULL;
}

static struct ftl_data_superblock *sb_dsb_take_recovery_slot(
    struct ftl_dsb_mgr *mgr, u64 id)
{
    struct ftl_data_superblock *dsb;

    if (!mgr || !mgr->free_list || id == 0) {
        return NULL;
    }

    dsb = mgr->free_list;
    sb_dsb_list_remove(&mgr->free_list, dsb);
    sb_dsb_reset_group(dsb);
    dsb->id = id;
    if (mgr->next_group_id <= id) {
        mgr->next_group_id = id + 1;
    }
    return dsb;
}

static void sb_dsb_link_recovered_group(struct ftl_dsb_mgr *mgr,
                                        struct ftl_data_superblock *dsb)
{
    if (!mgr || !dsb) {
        return;
    }

    switch (dsb->state) {
    case FTL_DSB_OPEN:
        sb_dsb_list_add_head(&mgr->open_list, dsb);
        break;
    case FTL_DSB_CLOSED:
        sb_dsb_list_add_head(&mgr->closed_list, dsb);
        break;
    case FTL_DSB_GC:
    case FTL_DSB_ERASING:
        sb_dsb_list_add_head(&mgr->gc_list, dsb);
        break;
    case FTL_DSB_RETIRED:
        break;
    case FTL_DSB_FREE:
    default:
        dsb->state = FTL_DSB_FREE;
        sb_dsb_list_add_head(&mgr->free_list, dsb);
        break;
    }
}

static int sb_dsb_restore_from_buffer(struct ftl_dsb_mgr *mgr,
                                      const u8 *buf, u64 buf_len,
                                      u64 record_count)
{
    u64 off = 0;
    u64 rec_idx;

    if (!mgr || !buf) {
        return HFSSS_ERR_INVAL;
    }

    sb_dsb_reset_for_recovery(mgr);
    mutex_lock(&mgr->lock, 0);
    for (rec_idx = 0; rec_idx < record_count; rec_idx++) {
        struct dsb_ckpt_record rec;
        struct ftl_data_superblock *dsb;
        u32 member_idx;

        if (off + sizeof(rec) > buf_len) {
            mutex_unlock(&mgr->lock);
            return HFSSS_ERR_IO;
        }
        memcpy(&rec, buf + off, sizeof(rec));
        off += sizeof(rec);

        if (rec.member_count > FTL_DSB_MAX_MEMBERS ||
            rec.data_member_count > rec.member_count ||
            rec.parity_member_count > rec.member_count ||
            rec.id == 0) {
            mutex_unlock(&mgr->lock);
            return HFSSS_ERR_IO;
        }

        dsb = sb_dsb_take_recovery_slot(mgr, rec.id);
        if (!dsb) {
            mutex_unlock(&mgr->lock);
            return HFSSS_ERR_NOSPC;
        }

        dsb->state = (enum ftl_dsb_state)rec.state;
        dsb->member_count = rec.member_count;
        dsb->data_member_count = rec.data_member_count;
        dsb->parity_member_count = rec.parity_member_count;
        dsb->write_row = rec.write_row;
        dsb->write_member = rec.write_member;
        dsb->pages_per_member = rec.pages_per_member;
        atomic_store_explicit(&dsb->valid_pages, rec.valid_pages,
                              memory_order_relaxed);
        atomic_store_explicit(&dsb->invalid_pages, rec.invalid_pages,
                              memory_order_relaxed);
        atomic_store_explicit(&dsb->pending_writes, 0,
                              memory_order_relaxed);
        dsb->seal_requested = false;
        dsb->erase_count_min = rec.erase_count_min;
        dsb->erase_count_max = rec.erase_count_max;
        dsb->last_write_ts = rec.last_write_ts;

        for (member_idx = 0; member_idx < rec.member_count; member_idx++) {
            struct dsb_member_ckpt_record mrec;
            struct ftl_dsb_member *member = &dsb->members[member_idx];
            struct block_desc *bd = NULL;

            if (off + sizeof(mrec) > buf_len) {
                mutex_unlock(&mgr->lock);
                return HFSSS_ERR_IO;
            }
            memcpy(&mrec, buf + off, sizeof(mrec));
            off += sizeof(mrec);

            if (mrec.dsb_id != rec.id || mrec.member_index >= rec.member_count) {
                mutex_unlock(&mgr->lock);
                return HFSSS_ERR_IO;
            }

            member = &dsb->members[mrec.member_index];
            member->lane_id = mrec.lane_id;
            member->channel = mrec.channel;
            member->chip = mrec.chip;
            member->die = mrec.die;
            member->plane = mrec.plane;
            member->active = mrec.active != 0;
            member->parity = mrec.parity != 0;

            if (member->active && mgr->block_mgr) {
                bd = block_find_by_coords(mgr->block_mgr, mrec.channel,
                                          mrec.chip, mrec.die, mrec.plane,
                                          mrec.block_id);
                if (!bd || bd->state == FTL_BLOCK_RESERVED ||
                    bd->state == FTL_BLOCK_BAD) {
                    mutex_unlock(&mgr->lock);
                    return HFSSS_ERR_IO;
                }
                bd->dsb_id = rec.id;
                bd->dsb_member = mrec.member_index;
            }
            member->block = bd;
        }

        sb_dsb_link_recovered_group(mgr, dsb);
    }
    mutex_unlock(&mgr->lock);

    return HFSSS_OK;
}

static void sb_dsb_rebuild_live_counts(struct ftl_dsb_mgr *mgr,
                                       struct mapping_ctx *mapping)
{
    u64 i;

    if (!mgr || !mgr->groups || !mapping || !mgr->block_mgr) {
        return;
    }

    for (i = 0; i < mgr->group_count; i++) {
        atomic_store_explicit(&mgr->groups[i].valid_pages, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&mgr->groups[i].invalid_pages, 0,
                              memory_order_relaxed);
        atomic_store_explicit(&mgr->groups[i].pending_writes, 0,
                              memory_order_relaxed);
        mgr->groups[i].seal_requested = false;
    }

    for (i = 0; i < mapping->l2p_size; i++) {
        struct block_desc *bd;
        struct ftl_data_superblock *dsb;
        union ppn ppn;

        if (!mapping->l2p_table[i].valid) {
            continue;
        }

        ppn = mapping->l2p_table[i].ppn;
        bd = block_find_by_coords(mgr->block_mgr,
                                  ppn.bits.channel, ppn.bits.chip,
                                  ppn.bits.die, ppn.bits.plane,
                                  ppn.bits.block);
        if (!bd || bd->dsb_id == 0) {
            continue;
        }

        dsb = sb_dsb_find_by_id(mgr, bd->dsb_id);
        if (dsb) {
            atomic_fetch_add_explicit(&dsb->valid_pages, 1,
                                      memory_order_relaxed);
        }
    }
}

static enum ftl_block_state sb_dsb_block_state(enum ftl_dsb_state state,
                                               u32 valid_pages)
{
    switch (state) {
    case FTL_DSB_OPEN:
        return FTL_BLOCK_OPEN;
    case FTL_DSB_CLOSED:
        return FTL_BLOCK_CLOSED;
    case FTL_DSB_GC:
    case FTL_DSB_ERASING:
        return FTL_BLOCK_GC;
    case FTL_DSB_FREE:
    case FTL_DSB_RETIRED:
    default:
        return valid_pages > 0 ? FTL_BLOCK_CLOSED : FTL_BLOCK_FREE;
    }
}

/* ------------------------------------------------------------------ */
/* sb_init                                                             */
/* ------------------------------------------------------------------ */

int sb_init(struct superblock_ctx *sb, struct block_mgr *mgr,
            struct hal_ctx *hal, struct ftl_config *config)
{
    u32 count, ch;
    int ret;

    if (!sb || !mgr || !hal || !config) {
        return HFSSS_ERR_INVAL;
    }

    memset(sb, 0, sizeof(*sb));

    count = config->channel_count;
    if (count > SB_MAX_BLOCKS) {
        count = SB_MAX_BLOCKS;
    }
    sb->block_count = count;

    for (ch = 0; ch < count; ch++) {
        u32 block_id = config->blocks_per_plane - 1;
        struct block_desc *bd;

        bd = block_find_by_coords(mgr, ch, 0, 0, 0, block_id);
        if (!bd) {
            return HFSSS_ERR_NOENT;
        }

        ret = block_mark_reserved(mgr, bd);
        if (ret != HFSSS_OK) {
            return ret;
        }

        sb->blocks[ch].channel  = ch;
        sb->blocks[ch].chip     = 0;
        sb->blocks[ch].die      = 0;
        sb->blocks[ch].plane    = 0;
        sb->blocks[ch].block_id = block_id;
    }

    sb->page_size       = config->page_size;
    sb->pages_per_block = config->pages_per_block;

    sb->page_buf = (u8 *)calloc(1, sb->page_size);
    if (!sb->page_buf) {
        return HFSSS_ERR_NOMEM;
    }

    /* Half a block worth of journal entries */
    {
        u32 entries_per_page = (sb->page_size - sizeof(struct sb_page_header))
                               / sizeof(struct journal_entry);
        sb->journal_trigger = sb->pages_per_block * entries_per_page / 2;
    }

    sb->hal         = hal;
    sb->initialized = true;

    return HFSSS_OK;
}

/* ------------------------------------------------------------------ */
/* sb_cleanup                                                          */
/* ------------------------------------------------------------------ */

void sb_cleanup(struct superblock_ctx *sb)
{
    if (!sb) {
        return;
    }
    free(sb->page_buf);
    memset(sb, 0, sizeof(*sb));
}

/* ------------------------------------------------------------------ */
/* sb_checkpoint_write                                                 */
/* ------------------------------------------------------------------ */

int sb_checkpoint_write(struct superblock_ctx *sb, struct mapping_ctx *mapping)
{
    return sb_checkpoint_write_ex(sb, mapping, NULL);
}

int sb_checkpoint_write_ex(struct superblock_ctx *sb,
                           struct mapping_ctx *mapping,
                           struct ftl_dsb_mgr *dsb_mgr)
{
    u32 entries_per_page;
    u32 valid_count = 0;
    u64 dsb_record_count = 0;
    u64 dsb_bytes = 0;
    u32 dsb_pages = 0;
    u32 total_pages;
    u32 page_index;
    u32 data_size;
    u8 *dsb_buf = NULL;
    int ret;
    u64 lba;

    if (!sb || !sb->initialized || !mapping) {
        return HFSSS_ERR_INVAL;
    }

    sb->ckpt_sequence++;

    /* Rotate to next block and erase it */
    sb->active_block_idx = (sb->active_block_idx + 1) % sb->block_count;
    ret = sb_erase_block(sb, sb->active_block_idx);
    if (ret != HFSSS_OK) {
        return ret;
    }
    sb->current_page = 0;

    /* Count valid L2P entries */
    for (lba = 0; lba < mapping->l2p_size; lba++) {
        if (mapping->l2p_table[lba].valid) {
            valid_count++;
        }
    }

    entries_per_page = (sb->page_size - sizeof(struct sb_page_header))
                       / sizeof(struct ckpt_entry);
    data_size = sb->page_size - sizeof(struct sb_page_header);
    if (dsb_mgr && dsb_mgr->enabled && dsb_mgr->groups) {
        dsb_record_count = sb_dsb_record_count(dsb_mgr);
        dsb_bytes = sb_dsb_serialized_bytes(dsb_mgr);
        if (dsb_bytes > 0) {
            dsb_pages = (u32)((dsb_bytes + data_size - 1) / data_size);
            dsb_buf = (u8 *)malloc(dsb_bytes);
            if (!dsb_buf) {
                return HFSSS_ERR_NOMEM;
            }
            ret = sb_dsb_fill_buffer(dsb_mgr, dsb_buf, dsb_bytes);
            if (ret != HFSSS_OK) {
                free(dsb_buf);
                return ret;
            }
        }
    }

    /* header page + data pages + end page */
    total_pages = 1 + (valid_count + entries_per_page - 1) / entries_per_page +
                  dsb_pages + (dsb_pages > 0 ? 1U : 0U) + 1;

    /* --- Write header page --- */
    {
        struct sb_page_header *hdr;

        memset(sb->page_buf, 0xFF, sb->page_size);
        hdr = (struct sb_page_header *)sb->page_buf;
        hdr->magic       = SB_HEADER_MAGIC;
        hdr->page_type   = SB_PAGE_HEADER;
        hdr->sequence    = sb->ckpt_sequence;
        hdr->page_index  = 0;
        hdr->total_pages = total_pages;
        hdr->reserved    = dsb_mgr ? SB_CKPT_FORMAT_V2 : SB_CKPT_FORMAT_V1;
        if (dsb_mgr) {
            struct sb_checkpoint_manifest manifest;

            memset(&manifest, 0, sizeof(manifest));
            manifest.format_version = SB_CKPT_FORMAT_V2;
            manifest.ckpt_sequence = sb->ckpt_sequence;
            manifest.l2p_entry_count = valid_count;
            manifest.dsb_record_count = dsb_record_count;
            manifest.journal_entry_count = sb->journal_entry_count;
            memcpy(sb->page_buf + sizeof(struct sb_page_header),
                   &manifest, sizeof(manifest));
        }
        hdr->crc32       = hfsss_crc32(sb->page_buf + sizeof(struct sb_page_header),
                                        sb->page_size - sizeof(struct sb_page_header));

        ret = sb_write_page(sb, sb->active_block_idx, sb->current_page,
                            sb->page_buf);
        if (ret != HFSSS_OK) {
            free(dsb_buf);
            return ret;
        }
        sb->current_page++;
    }

    /* --- Write checkpoint data pages --- */
    page_index = 0;
    sb->buf_used = 0;
    memset(sb->page_buf, 0xFF, sb->page_size);

    for (lba = 0; lba < mapping->l2p_size; lba++) {
        if (!mapping->l2p_table[lba].valid) {
            continue;
        }

        {
            struct ckpt_entry *entry;
            u32 offset = sizeof(struct sb_page_header) + sb->buf_used;

            entry = (struct ckpt_entry *)(sb->page_buf + offset);
            entry->lba     = lba;
            entry->ppn_raw = mapping->l2p_table[lba].ppn.raw;
            sb->buf_used += sizeof(struct ckpt_entry);
        }

        /* Flush full page */
        if (sb->buf_used + sizeof(struct ckpt_entry) > data_size) {
            struct sb_page_header *hdr = (struct sb_page_header *)sb->page_buf;
            hdr->magic       = SB_CKPT_MAGIC;
            hdr->page_type   = SB_PAGE_CKPT_DATA;
            hdr->sequence    = sb->ckpt_sequence;
            hdr->page_index  = page_index;
            hdr->total_pages = total_pages;
            hdr->crc32       = hfsss_crc32(sb->page_buf + sizeof(struct sb_page_header),
                                            sb->buf_used);
            hdr->reserved    = 0;

            ret = sb_write_page(sb, sb->active_block_idx, sb->current_page,
                                sb->page_buf);
            if (ret != HFSSS_OK) {
                free(dsb_buf);
                return ret;
            }
            sb->current_page++;
            page_index++;
            sb->buf_used = 0;
            memset(sb->page_buf, 0xFF, sb->page_size);
        }
    }

    /* Flush remaining partial page */
    if (sb->buf_used > 0) {
        struct sb_page_header *hdr = (struct sb_page_header *)sb->page_buf;
        hdr->magic       = SB_CKPT_MAGIC;
        hdr->page_type   = SB_PAGE_CKPT_DATA;
        hdr->sequence    = sb->ckpt_sequence;
        hdr->page_index  = page_index;
        hdr->total_pages = total_pages;
        hdr->crc32       = hfsss_crc32(sb->page_buf + sizeof(struct sb_page_header),
                                        sb->buf_used);
        hdr->reserved    = 0;

        ret = sb_write_page(sb, sb->active_block_idx, sb->current_page,
                            sb->page_buf);
        if (ret != HFSSS_OK) {
            free(dsb_buf);
            return ret;
        }
        sb->current_page++;
        page_index++;
        sb->buf_used = 0;
    }

    if (dsb_buf && dsb_bytes > 0) {
        u64 off = 0;
        u32 dsb_page_index = 0;

        while (off < dsb_bytes) {
            struct sb_page_header *hdr;
            u32 chunk = (u32)MIN((u64)data_size, dsb_bytes - off);

            memset(sb->page_buf, 0xFF, sb->page_size);
            memcpy(sb->page_buf + sizeof(struct sb_page_header),
                   dsb_buf + off, chunk);
            hdr = (struct sb_page_header *)sb->page_buf;
            hdr->magic       = SB_CKPT_MAGIC;
            hdr->page_type   = SB_PAGE_DSB_DATA;
            hdr->sequence    = sb->ckpt_sequence;
            hdr->page_index  = dsb_page_index;
            hdr->total_pages = total_pages;
            hdr->crc32       = hfsss_crc32(
                sb->page_buf + sizeof(struct sb_page_header), data_size);
            hdr->reserved    = 0;

            ret = sb_write_page(sb, sb->active_block_idx, sb->current_page,
                                sb->page_buf);
            if (ret != HFSSS_OK) {
                free(dsb_buf);
                return ret;
            }
            sb->current_page++;
            dsb_page_index++;
            off += chunk;
        }

        memset(sb->page_buf, 0xFF, sb->page_size);
        {
            struct sb_page_header *hdr = (struct sb_page_header *)sb->page_buf;
            hdr->magic       = SB_CKPT_MAGIC;
            hdr->page_type   = SB_PAGE_DSB_END;
            hdr->sequence    = sb->ckpt_sequence;
            hdr->page_index  = dsb_page_index;
            hdr->total_pages = total_pages;
            hdr->crc32       = 0;
            hdr->reserved    = 0;

            ret = sb_write_page(sb, sb->active_block_idx, sb->current_page,
                                sb->page_buf);
            if (ret != HFSSS_OK) {
                free(dsb_buf);
                return ret;
            }
            sb->current_page++;
        }
    }

    /* --- Write end page --- */
    {
        struct sb_page_header *hdr;

        memset(sb->page_buf, 0xFF, sb->page_size);
        hdr = (struct sb_page_header *)sb->page_buf;
        hdr->magic       = SB_CKPT_MAGIC;
        hdr->page_type   = SB_PAGE_CKPT_END;
        hdr->sequence    = sb->ckpt_sequence;
        hdr->page_index  = page_index;
        hdr->total_pages = total_pages;
        hdr->crc32       = 0;
        hdr->reserved    = 0;

        ret = sb_write_page(sb, sb->active_block_idx, sb->current_page,
                            sb->page_buf);
        if (ret != HFSSS_OK) {
            free(dsb_buf);
            return ret;
        }
        sb->current_page++;
    }

    /* Reset journal state for fresh journal writes after checkpoint */
    sb->journal_entry_count = 0;
    sb->journal_sequence    = 0;
    sb->buf_used            = 0;

    free(dsb_buf);
    return HFSSS_OK;
}

/* ------------------------------------------------------------------ */
/* sb_checkpoint_read                                                  */
/* ------------------------------------------------------------------ */

int sb_checkpoint_read(struct superblock_ctx *sb, struct mapping_ctx *mapping)
{
    return sb_checkpoint_read_ex(sb, mapping, NULL);
}

int sb_checkpoint_read_ex(struct superblock_ctx *sb,
                          struct mapping_ctx *mapping,
                          struct ftl_dsb_mgr *dsb_mgr)
{
    u64 best_seq = 0;
    u32 best_idx = 0;
    struct sb_checkpoint_manifest manifest;
    u32 format_version = SB_CKPT_FORMAT_V1;
    bool found = false;
    u32 i;
    int ret;

    if (!sb || !sb->initialized || !mapping) {
        return HFSSS_ERR_INVAL;
    }

    /* Scan page 0 of each superblock to find the latest checkpoint */
    for (i = 0; i < sb->block_count; i++) {
        struct sb_page_header *hdr;

        memset(sb->page_buf, 0xFF, sb->page_size);
        ret = sb_read_page(sb, i, 0, sb->page_buf);
        if (ret != HFSSS_OK) {
            continue;
        }

        hdr = (struct sb_page_header *)sb->page_buf;
        if (hdr->magic != SB_HEADER_MAGIC) {
            continue;
        }

        if (!found || hdr->sequence > best_seq) {
            memset(&manifest, 0, sizeof(manifest));
            if (hdr->reserved == SB_CKPT_FORMAT_V2) {
                memcpy(&manifest,
                       sb->page_buf + sizeof(struct sb_page_header),
                       sizeof(manifest));
                if (manifest.format_version == SB_CKPT_FORMAT_V2) {
                    format_version = SB_CKPT_FORMAT_V2;
                } else {
                    format_version = SB_CKPT_FORMAT_V1;
                }
            } else {
                format_version = SB_CKPT_FORMAT_V1;
            }
            best_seq = hdr->sequence;
            best_idx = i;
            found = true;
        }
    }

    if (!found) {
        return HFSSS_ERR_NOENT;
    }

    sb->ckpt_sequence   = best_seq;
    sb->active_block_idx = best_idx;

    /* Read checkpoint data pages starting from page 1 */
    {
        u32 page = 1;
        u32 data_size = sb->page_size - sizeof(struct sb_page_header);
        u32 entries_per_page = data_size / sizeof(struct ckpt_entry);
        u8 *dsb_buf = NULL;
        u64 dsb_buf_len = 0;
        u64 dsb_buf_cap = 0;

        for (;;) {
            struct sb_page_header *hdr;
            u32 crc;

            if (page >= sb->pages_per_block) {
                break;
            }

            memset(sb->page_buf, 0xFF, sb->page_size);
            ret = sb_read_page(sb, best_idx, page, sb->page_buf);
            if (ret != HFSSS_OK) {
                break;
            }

            hdr = (struct sb_page_header *)sb->page_buf;

            if (hdr->magic != SB_CKPT_MAGIC) {
                break;
            }

            if (hdr->page_type == SB_PAGE_CKPT_END) {
                /* Reached end marker */
                page++;
                break;
            }

            if (hdr->page_type == SB_PAGE_DSB_DATA) {
                if (format_version != SB_CKPT_FORMAT_V2) {
                    free(dsb_buf);
                    return HFSSS_ERR_IO;
                }

                crc = hfsss_crc32(
                    sb->page_buf + sizeof(struct sb_page_header), data_size);
                if (crc != hdr->crc32) {
                    free(dsb_buf);
                    return HFSSS_ERR_IO;
                }

                if (dsb_mgr) {
                    if (dsb_buf_len + data_size > dsb_buf_cap) {
                        u64 new_cap = dsb_buf_cap == 0 ? data_size : dsb_buf_cap;
                        u8 *new_buf;
                        while (new_cap < dsb_buf_len + data_size) {
                            new_cap *= 2;
                        }
                        new_buf = (u8 *)realloc(dsb_buf, new_cap);
                        if (!new_buf) {
                            free(dsb_buf);
                            return HFSSS_ERR_NOMEM;
                        }
                        dsb_buf = new_buf;
                        dsb_buf_cap = new_cap;
                    }
                    memcpy(dsb_buf + dsb_buf_len,
                           sb->page_buf + sizeof(struct sb_page_header),
                           data_size);
                    dsb_buf_len += data_size;
                }

                page++;
                continue;
            }

            if (hdr->page_type == SB_PAGE_DSB_END) {
                if (format_version != SB_CKPT_FORMAT_V2) {
                    free(dsb_buf);
                    return HFSSS_ERR_IO;
                }
                if (dsb_mgr) {
                    ret = sb_dsb_restore_from_buffer(
                        dsb_mgr, dsb_buf ? dsb_buf : (const u8 *)"",
                        dsb_buf_len, manifest.dsb_record_count);
                    free(dsb_buf);
                    dsb_buf = NULL;
                    if (ret != HFSSS_OK) {
                        return ret;
                    }
                }
                page++;
                continue;
            }

            if (hdr->page_type != SB_PAGE_CKPT_DATA) {
                free(dsb_buf);
                break;
            }

            /* Determine actual data size: for the last data page it may be
             * less than a full page.  We use the stored CRC to verify
             * whatever was written.  Compute CRC over max possible data
             * portion and compare; on partial pages the remaining 0xFF
             * bytes were included in the original CRC calculation. */
            {
                u32 entry_count = entries_per_page;
                u32 used = entry_count * sizeof(struct ckpt_entry);
                u32 j;

                /* Verify CRC */
                crc = hfsss_crc32(sb->page_buf + sizeof(struct sb_page_header),
                                  used);

                /* If CRC does not match with full page, try scanning fewer
                 * entries (partial last page). Walk backwards. */
                if (crc != hdr->crc32) {
                    /* Try all possible smaller sizes */
                    bool crc_ok = false;
                    for (used = sizeof(struct ckpt_entry);
                         used <= entry_count * sizeof(struct ckpt_entry);
                         used += sizeof(struct ckpt_entry)) {
                        crc = hfsss_crc32(
                            sb->page_buf + sizeof(struct sb_page_header),
                            used);
                        if (crc == hdr->crc32) {
                            entry_count = used / sizeof(struct ckpt_entry);
                            crc_ok = true;
                            break;
                        }
                    }
                    if (!crc_ok) {
                        free(dsb_buf);
                        return HFSSS_ERR_IO;
                    }
                }

                for (j = 0; j < entry_count; j++) {
                    struct ckpt_entry *entry;
                    union ppn ppn;
                    u32 off = sizeof(struct sb_page_header)
                              + j * sizeof(struct ckpt_entry);

                    entry = (struct ckpt_entry *)(sb->page_buf + off);
                    if (entry->lba == U64_MAX && entry->ppn_raw == U64_MAX) {
                        /* Erased slot — skip */
                        continue;
                    }
                    ppn.raw = entry->ppn_raw;
                    mapping_direct_set(mapping, entry->lba, ppn);
                }
            }

            page++;
        }

        if (format_version == SB_CKPT_FORMAT_V2 && dsb_mgr &&
            manifest.dsb_record_count == 0) {
            sb_dsb_reset_for_recovery(dsb_mgr);
        }
        free(dsb_buf);

        /* Store position for journal replay */
        sb->current_page = page;
    }

    return HFSSS_OK;
}

/* ------------------------------------------------------------------ */
/* sb_journal_append                                                   */
/* ------------------------------------------------------------------ */

int sb_journal_append(struct superblock_ctx *sb, enum journal_op op,
                      u64 lba, u64 ppn_raw)
{
    return sb_journal_append_range(sb, op, lba, ppn_raw, 1, 0);
}

int sb_journal_append_range(struct superblock_ctx *sb, enum journal_op op,
                            u64 lba, u64 ppn_raw, u64 length, u64 dsb_id)
{
    struct journal_entry je;
    u32 data_size;
    int ret;

    if (!sb || !sb->initialized) {
        return HFSSS_ERR_INVAL;
    }
    if (length == 0) {
        return HFSSS_ERR_INVAL;
    }

    je.op       = (u32)op;
    je.flags    = 0;
    je.lba      = lba;
    je.ppn_raw  = ppn_raw;
    je.sequence = sb->journal_sequence++;
    je.length   = length;
    je.dsb_id   = dsb_id;

    /* First entry on a fresh page: clear buffer */
    if (sb->buf_used == 0) {
        memset(sb->page_buf, 0xFF, sb->page_size);
    }

    memcpy(sb->page_buf + sizeof(struct sb_page_header) + sb->buf_used,
           &je, sizeof(je));
    sb->buf_used += sizeof(struct journal_entry);
    sb->journal_entry_count++;

    data_size = sb->page_size - sizeof(struct sb_page_header);

    /* Flush the page when it cannot hold another entry */
    if (sb->buf_used + sizeof(struct journal_entry) > data_size) {
        struct sb_page_header *hdr = (struct sb_page_header *)sb->page_buf;

        hdr->magic       = SB_JRNL_MAGIC;
        hdr->page_type   = SB_PAGE_JRNL_DATA;
        hdr->sequence    = sb->ckpt_sequence;
        hdr->page_index  = sb->current_page;
        hdr->total_pages = 0; /* unknown for journal */
        hdr->crc32       = hfsss_crc32(sb->page_buf + sizeof(struct sb_page_header),
                                        sb->buf_used);
        hdr->reserved    = 0;

        ret = sb_write_page(sb, sb->active_block_idx, sb->current_page,
                            sb->page_buf);
        if (ret != HFSSS_OK) {
            return ret;
        }

        ret = sb_advance_page(sb);
        if (ret != HFSSS_OK) {
            return ret;
        }

        sb->buf_used = 0;
    }

    return HFSSS_OK;
}

/* ------------------------------------------------------------------ */
/* sb_journal_flush                                                    */
/* ------------------------------------------------------------------ */

int sb_journal_flush(struct superblock_ctx *sb)
{
    int ret;

    if (!sb || !sb->initialized) {
        return HFSSS_ERR_INVAL;
    }

    if (sb->buf_used == 0) {
        return HFSSS_OK;
    }

    /* Remaining bytes after the entries are already 0xFF from memset */
    {
        struct sb_page_header *hdr = (struct sb_page_header *)sb->page_buf;

        hdr->magic       = SB_JRNL_MAGIC;
        hdr->page_type   = SB_PAGE_JRNL_DATA;
        hdr->sequence    = sb->ckpt_sequence;
        hdr->page_index  = sb->current_page;
        hdr->total_pages = 0;
        hdr->crc32       = hfsss_crc32(sb->page_buf + sizeof(struct sb_page_header),
                                        sb->buf_used);
        hdr->reserved    = 0;

        ret = sb_write_page(sb, sb->active_block_idx, sb->current_page,
                            sb->page_buf);
        if (ret != HFSSS_OK) {
            return ret;
        }
    }

    ret = sb_advance_page(sb);
    if (ret != HFSSS_OK) {
        return ret;
    }

    sb->buf_used = 0;

    return HFSSS_OK;
}

/* ------------------------------------------------------------------ */
/* sb_journal_replay                                                   */
/* ------------------------------------------------------------------ */

int sb_journal_replay(struct superblock_ctx *sb, struct mapping_ctx *mapping)
{
    u32 block_idx;
    u32 page;
    u32 data_size;
    u32 entries_per_page;

    if (!sb || !sb->initialized || !mapping) {
        return HFSSS_ERR_INVAL;
    }

    block_idx = sb->active_block_idx;
    page      = sb->current_page;
    data_size = sb->page_size - sizeof(struct sb_page_header);
    entries_per_page = data_size / sizeof(struct journal_entry);

    /* Scan pages starting from the position after the last CKPT_END */
    for (;;) {
        struct sb_page_header *hdr;
        u32 crc;
        u32 j;
        int ret;

        if (page >= sb->pages_per_block) {
            /* Move to the next superblock */
            block_idx = (block_idx + 1) % sb->block_count;
            page = 0;
            /* If we wrapped all the way around, stop */
            if (block_idx == sb->active_block_idx) {
                break;
            }
        }

        memset(sb->page_buf, 0xFF, sb->page_size);
        ret = sb_read_page(sb, block_idx, page, sb->page_buf);
        if (ret != HFSSS_OK) {
            break;
        }

        hdr = (struct sb_page_header *)sb->page_buf;
        if (hdr->magic != SB_JRNL_MAGIC ||
            hdr->page_type != SB_PAGE_JRNL_DATA) {
            break;
        }

        /* Verify CRC — determine the actual data length.
         * Try full page first, then scan for the matching size. */
        {
            bool crc_ok = false;
            u32 try_used;

            for (try_used = entries_per_page * sizeof(struct journal_entry);
                 try_used >= sizeof(struct journal_entry);
                 try_used -= sizeof(struct journal_entry)) {
                crc = hfsss_crc32(sb->page_buf + sizeof(struct sb_page_header),
                                  try_used);
                if (crc == hdr->crc32) {
                    entries_per_page = try_used / sizeof(struct journal_entry);
                    crc_ok = true;
                    break;
                }
            }

            if (!crc_ok) {
                /* CRC failure marks the crash boundary */
                break;
            }
        }

        for (j = 0; j < entries_per_page; j++) {
            struct journal_entry *je;
            u32 off = sizeof(struct sb_page_header)
                      + j * sizeof(struct journal_entry);

            je = (struct journal_entry *)(sb->page_buf + off);

            if (je->op == (u32)JRNL_OP_WRITE) {
                union ppn ppn;
                ppn.raw = je->ppn_raw;
                mapping_direct_set(mapping, je->lba, ppn);
            } else if (je->op == (u32)JRNL_OP_TRIM) {
                mapping_direct_clear(mapping, je->lba);
            } else if (je->op == (u32)JRNL_OP_TRIM_RANGE) {
                u64 trim_idx;
                for (trim_idx = 0; trim_idx < je->length; trim_idx++) {
                    mapping_direct_clear(mapping, je->lba + trim_idx);
                }
            }
        }

        sb->journal_sequence = entries_per_page > 0
            ? ((struct journal_entry *)(sb->page_buf
                + sizeof(struct sb_page_header)
                + (entries_per_page - 1) * sizeof(struct journal_entry)))->sequence + 1
            : sb->journal_sequence;

        page++;

        /* Recalculate entries_per_page for the next iteration */
        entries_per_page = data_size / sizeof(struct journal_entry);
    }

    /* Update position for continued journal writes */
    sb->active_block_idx = block_idx;
    sb->current_page     = page;
    sb->buf_used         = 0;
    sb->journal_entry_count = 0;

    return HFSSS_OK;
}

/* ------------------------------------------------------------------ */
/* sb_recover                                                          */
/* ------------------------------------------------------------------ */

int sb_recover(struct superblock_ctx *sb, struct mapping_ctx *mapping,
               struct block_mgr *mgr)
{
    return sb_recover_ex(sb, mapping, mgr, NULL);
}

int sb_recover_ex(struct superblock_ctx *sb, struct mapping_ctx *mapping,
                  struct block_mgr *mgr, struct ftl_dsb_mgr *dsb_mgr)
{
    int ret;
    u64 i;

    if (!sb || !mapping || !mgr) {
        return HFSSS_ERR_INVAL;
    }

    /* Load L2P from the latest checkpoint */
    ret = sb_checkpoint_read_ex(sb, mapping, dsb_mgr);
    if (ret != HFSSS_OK) {
        return ret;
    }

    /* Apply journal entries on top */
    ret = sb_journal_replay(sb, mapping);
    if (ret != HFSSS_OK) {
        return ret;
    }

    /* Rebuild P2L from L2P */
    ret = mapping_rebuild_p2l(mapping);
    if (ret != HFSSS_OK) {
        return ret;
    }

    /* Reset valid_page_count for all non-reserved, non-bad blocks */
    for (i = 0; i < mgr->total_blocks; i++) {
        struct block_desc *bd = &mgr->blocks[i];
        if (bd->state != FTL_BLOCK_RESERVED && bd->state != FTL_BLOCK_BAD) {
            atomic_store_explicit(&bd->valid_page_count, 0, memory_order_relaxed);
            atomic_store_explicit(&bd->invalid_page_count, 0, memory_order_relaxed);
        }
    }

    /* Scan L2P to rebuild valid_page_count per block */
    for (i = 0; i < mapping->l2p_size; i++) {
        if (mapping->l2p_table[i].valid) {
            union ppn ppn = mapping->l2p_table[i].ppn;
            struct block_desc *bd = block_find_by_coords(
                mgr, ppn.bits.channel, ppn.bits.chip, ppn.bits.die,
                ppn.bits.plane, ppn.bits.block);
            if (bd) {
                atomic_fetch_add_explicit(&bd->valid_page_count, 1,
                                          memory_order_relaxed);
            }
        }
    }

    /* Assign block states based on valid_page_count */
    for (i = 0; i < mgr->total_blocks; i++) {
        struct block_desc *bd = &mgr->blocks[i];
        if (bd->state == FTL_BLOCK_RESERVED || bd->state == FTL_BLOCK_BAD) {
            continue;
        }
        if (dsb_mgr && bd->dsb_id != 0) {
            struct ftl_data_superblock *dsb =
                sb_dsb_find_by_id(dsb_mgr, bd->dsb_id);
            bd->state = sb_dsb_block_state(
                dsb ? dsb->state : FTL_DSB_FREE,
                atomic_load_explicit(&bd->valid_page_count,
                                     memory_order_relaxed));
        } else if (atomic_load_explicit(&bd->valid_page_count, memory_order_relaxed) > 0) {
            bd->state = FTL_BLOCK_CLOSED;
        } else {
            bd->state = FTL_BLOCK_FREE;
        }
    }

    sb_dsb_rebuild_live_counts(dsb_mgr, mapping);

    /* Rebuild linked lists from scratch */
    sb_rebuild_block_lists(mgr);

    return HFSSS_OK;
}

/* ------------------------------------------------------------------ */
/* sb_has_valid_checkpoint                                             */
/* ------------------------------------------------------------------ */

bool sb_has_valid_checkpoint(struct superblock_ctx *sb)
{
    u32 i;

    if (!sb || !sb->initialized) {
        return false;
    }

    for (i = 0; i < sb->block_count; i++) {
        struct sb_page_header *hdr;
        int ret;

        memset(sb->page_buf, 0xFF, sb->page_size);
        ret = sb_read_page(sb, i, 0, sb->page_buf);
        if (ret != HFSSS_OK) {
            continue;
        }

        hdr = (struct sb_page_header *)sb->page_buf;
        if (hdr->magic == SB_HEADER_MAGIC) {
            return true;
        }
    }

    return false;
}
