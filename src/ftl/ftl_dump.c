#include "ftl/ftl_dump.h"
#include "ftl/ftl.h"

#include <stdio.h>
#include <string.h>

#define FTL_DUMP_MAX_LEGACY_FLAT_L2P_LBAS (1ULL << 20)

static u32 ftl_dump_file_header_crc(struct ftl_dump_file_header *hdr)
{
    struct ftl_dump_file_header tmp;

    tmp = *hdr;
    tmp.header_crc32 = 0;
    return hfsss_crc32(&tmp, tmp.header_size);
}

static int ftl_dump_validate_file_header(const u8 *data, u64 len,
                                         struct ftl_dump_file_header *hdr_out)
{
    struct ftl_dump_file_header hdr;
    u32 crc;

    if (!data || !hdr_out || len < sizeof(hdr)) {
        return HFSSS_ERR_INVAL;
    }

    memcpy(&hdr, data, sizeof(hdr));
    if (hdr.magic != FTL_DUMP_MAGIC ||
        hdr.version != FTL_DUMP_VERSION ||
        hdr.header_size != sizeof(hdr) ||
        hdr.total_lbas == 0 ||
        hdr.page_size == 0 ||
        hdr.header_size > len) {
        return HFSSS_ERR_INVAL;
    }

    crc = ftl_dump_file_header_crc(&hdr);
    if (crc != hdr.header_crc32) {
        return HFSSS_ERR_IO;
    }

    *hdr_out = hdr;
    return HFSSS_OK;
}

static int ftl_dump_rebuild_apply_entry(struct ftl_dump_rebuild_ctx *ctx,
                                        u64 lba, u64 ppn_raw, u64 sequence,
                                        bool valid);

static int ftl_dump_rebuild_apply_raw(struct ftl_dump_rebuild_ctx *ctx,
                                      u64 lba, u64 ppn_raw, u64 sequence)
{
    bool valid = ppn_raw != 0;

    return ftl_dump_rebuild_apply_entry(ctx, lba, ppn_raw, sequence, valid);
}

static int ftl_dump_rebuild_apply_entry(struct ftl_dump_rebuild_ctx *ctx,
                                        u64 lba, u64 ppn_raw, u64 sequence,
                                        bool valid)
{
    struct ftl_dump_rebuild_entry *entry;

    if (!ctx || !ctx->initialized || lba >= ctx->total_lbas) {
        return HFSSS_ERR_INVAL;
    }

    entry = &ctx->l2p[lba];
    if (sequence < entry->sequence) {
        ctx->skipped_records++;
        return HFSSS_ERR_AGAIN;
    }

    entry->sequence = sequence;
    entry->ppn_raw = ppn_raw;
    entry->valid = valid;
    ctx->applied_records++;
    return HFSSS_OK;
}

static int ftl_dump_rebuild_clear_range(struct ftl_dump_rebuild_ctx *ctx,
                                        u64 start_lba, u64 count,
                                        u64 sequence)
{
    if (!ctx || !ctx->initialized || count == 0) {
        return HFSSS_ERR_INVAL;
    }

    for (u64 i = 0; i < count; i++) {
        u64 lba = start_lba + i;
        int ret;

        if (lba < start_lba || lba >= ctx->total_lbas) {
            ctx->skipped_records++;
            continue;
        }

        ret = ftl_dump_rebuild_apply_raw(ctx, lba, 0, sequence);
        if (ret != HFSSS_OK && ret != HFSSS_ERR_AGAIN) {
            return ret;
        }
    }

    return HFSSS_OK;
}

static const struct ftl_dump_map_dir_record *ftl_dump_find_map_dir(
    const struct ftl_dump_map_dir_record *dirs, u64 dir_count,
    const struct ftl_dump_map_page_record *page)
{
    for (u64 i = 0; i < dir_count; i++) {
        if (dirs[i].map_page_id == page->map_page_id &&
            dirs[i].base_lba == page->base_lba) {
            return &dirs[i];
        }
    }

    return NULL;
}

static u64 ftl_dump_next_pow2(u64 value)
{
    u64 cap = 1;

    while (cap < value && cap <= (U64_MAX >> 1)) {
        cap <<= 1;
    }

    return cap;
}

static int ftl_dump_p2l_insert(struct ftl_dump_rebuild_ctx *ctx,
                               u64 ppn_raw, u64 lba)
{
    u64 start;

    if (!ctx->p2l || ctx->p2l_capacity == 0) {
        return HFSSS_ERR_INVAL;
    }

    start = ppn_raw & (ctx->p2l_capacity - 1);
    for (u64 i = 0; i < ctx->p2l_capacity; i++) {
        u64 idx = (start + i) & (ctx->p2l_capacity - 1);
        struct ftl_dump_p2l_entry *entry = &ctx->p2l[idx];

        if (!entry->valid) {
            entry->valid = true;
            entry->ppn_raw = ppn_raw;
            entry->lba = lba;
            ctx->p2l_entries++;
            if (i != 0) {
                ctx->p2l_collisions += i;
            }
            return HFSSS_OK;
        }
        if (entry->ppn_raw == ppn_raw) {
            entry->lba = lba;
            if (i != 0) {
                ctx->p2l_collisions += i;
            }
            return HFSSS_OK;
        }
    }

    return HFSSS_ERR_NOSPC;
}

static int ftl_dump_rebuild_fill_report(struct ftl_dump_rebuild_ctx *ctx,
                                        struct ftl_dump_rebuild_report *report)
{
    if (!ctx || !ctx->initialized || !report) {
        return HFSSS_ERR_INVAL;
    }

    memset(report, 0, sizeof(*report));
    for (u64 i = 0; i < ctx->total_lbas; i++) {
        if (ctx->l2p[i].valid) {
            report->l2p_valid++;
        } else if (ctx->l2p[i].sequence != 0) {
            report->l2p_trimmed++;
        }
    }
    report->applied_records = ctx->applied_records;
    report->skipped_records = ctx->skipped_records;
    report->p2l_entries = ctx->p2l_entries;
    report->p2l_collisions = ctx->p2l_collisions;
    return HFSSS_OK;
}

int ftl_dump_header_init(struct ftl_dump_file_header *hdr,
                         u64 total_lbas, u64 page_size,
                         u64 snapshot_sequence)
{
    if (!hdr || total_lbas == 0 || page_size == 0) {
        return HFSSS_ERR_INVAL;
    }

    memset(hdr, 0, sizeof(*hdr));
    hdr->magic = FTL_DUMP_MAGIC;
    hdr->version = FTL_DUMP_VERSION;
    hdr->header_size = sizeof(*hdr);
    hdr->created_ns = get_time_ns();
    hdr->total_lbas = total_lbas;
    hdr->page_size = page_size;
    hdr->snapshot_sequence = snapshot_sequence;
    return HFSSS_OK;
}

int ftl_dump_section_crc(const void *data, u64 len, u32 *crc_out)
{
    if ((!data && len != 0) || !crc_out) {
        return HFSSS_ERR_INVAL;
    }

    *crc_out = hfsss_crc32(data, (size_t)len);
    return HFSSS_OK;
}

int ftl_dump_write_section_to_mem(u8 *dst, u64 dst_len,
                                  enum ftl_dump_section_type type,
                                  const void *payload, u64 payload_len,
                                  u64 base_sequence, u64 end_sequence,
                                  struct ftl_dump_section_header *out_hdr,
                                  u64 *written_out)
{
    struct ftl_dump_section_header hdr;
    u64 total_len = sizeof(hdr) + payload_len;
    int ret;

    if (!dst || (!payload && payload_len != 0) || !out_hdr || !written_out) {
        return HFSSS_ERR_INVAL;
    }
    if (dst_len < sizeof(hdr) || payload_len > dst_len - sizeof(hdr)) {
        return HFSSS_ERR_NOSPC;
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.type = (u32)type;
    hdr.version = FTL_DUMP_VERSION;
    hdr.offset = sizeof(hdr);
    hdr.length = payload_len;
    hdr.record_count = payload_len == 0 ? 0 : 1;
    hdr.base_sequence = base_sequence;
    hdr.end_sequence = end_sequence;

    ret = ftl_dump_section_crc(payload, payload_len, &hdr.crc32);
    if (ret != HFSSS_OK) {
        return ret;
    }

    memcpy(dst, &hdr, sizeof(hdr));
    if (payload_len != 0) {
        memcpy(dst + sizeof(hdr), payload, (size_t)payload_len);
    }
    *out_hdr = hdr;
    *written_out = total_len;
    return HFSSS_OK;
}

int ftl_dump_validate_section(const u8 *src, u64 src_len,
                              struct ftl_dump_section_header *hdr_out)
{
    struct ftl_dump_section_header hdr;
    u32 crc = 0;
    int ret;

    if (!src || !hdr_out || src_len < sizeof(hdr)) {
        return HFSSS_ERR_INVAL;
    }

    memcpy(&hdr, src, sizeof(hdr));
    if (hdr.version != FTL_DUMP_VERSION) {
        return HFSSS_ERR_INVAL;
    }
    if (hdr.offset < sizeof(hdr) || hdr.offset > src_len) {
        return HFSSS_ERR_INVAL;
    }
    if (hdr.length > src_len - hdr.offset) {
        return HFSSS_ERR_INVAL;
    }

    ret = ftl_dump_section_crc(src + hdr.offset, hdr.length, &crc);
    if (ret != HFSSS_OK) {
        return ret;
    }
    if (crc != hdr.crc32) {
        return HFSSS_ERR_IO;
    }

    *hdr_out = hdr;
    return HFSSS_OK;
}

int ftl_dump_rebuild_init(struct ftl_dump_rebuild_ctx *ctx, u64 total_lbas)
{
    if (!ctx || total_lbas == 0) {
        return HFSSS_ERR_INVAL;
    }

    memset(ctx, 0, sizeof(*ctx));
    ctx->l2p = calloc((size_t)total_lbas, sizeof(*ctx->l2p));
    if (!ctx->l2p) {
        return HFSSS_ERR_NOMEM;
    }
    ctx->total_lbas = total_lbas;
    ctx->initialized = true;
    return HFSSS_OK;
}

void ftl_dump_rebuild_cleanup(struct ftl_dump_rebuild_ctx *ctx)
{
    if (!ctx) {
        return;
    }

    free(ctx->l2p);
    free(ctx->p2l);
    memset(ctx, 0, sizeof(*ctx));
}

int ftl_dump_rebuild_apply_l2p_records(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_l2p_record *records,
    u64 count)
{
    if (!ctx || !ctx->initialized || (!records && count != 0)) {
        return HFSSS_ERR_INVAL;
    }

    for (u64 i = 0; i < count; i++) {
        int ret;

        if (records[i].lba >= ctx->total_lbas) {
            ctx->skipped_records++;
            continue;
        }

        bool valid = records[i].ppn_raw != 0 ||
                     (records[i].flags & FTL_DUMP_L2P_FLAG_VALID);

        ret = ftl_dump_rebuild_apply_entry(ctx, records[i].lba,
                                           records[i].ppn_raw,
                                           records[i].sequence, valid);
        if (ret != HFSSS_OK && ret != HFSSS_ERR_AGAIN) {
            return ret;
        }
    }

    return HFSSS_OK;
}

int ftl_dump_rebuild_apply_map_pages(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_map_dir_record *dirs,
    u64 dir_count,
    const struct ftl_dump_map_page_record *pages,
    u64 page_count)
{
    if (!ctx || !ctx->initialized ||
        (!dirs && dir_count != 0) || (!pages && page_count != 0)) {
        return HFSSS_ERR_INVAL;
    }

    for (u64 i = 0; i < dir_count; i++) {
        if (dirs[i].entry_count > FTL_DUMP_MAP_PAGE_ENTRIES) {
            return HFSSS_ERR_INVAL;
        }
    }

    for (u64 i = 0; i < page_count; i++) {
        const struct ftl_dump_map_page_record *page = &pages[i];
        const struct ftl_dump_map_dir_record *dir;

        if (page->entry_count > FTL_DUMP_MAP_PAGE_ENTRIES) {
            return HFSSS_ERR_INVAL;
        }

        dir = ftl_dump_find_map_dir(dirs, dir_count, page);
        if (!dir || page->entry_count > dir->entry_count) {
            ctx->skipped_records++;
            continue;
        }

        for (u32 j = 0; j < page->entry_count; j++) {
            const struct ftl_dump_map_page_entry *entry = &page->entries[j];
            u64 lba = page->base_lba + entry->lba_delta;
            int ret;

            switch (entry->state) {
            case FTL_DUMP_MAP_EMPTY:
                break;
            case FTL_DUMP_MAP_PRESENT:
                if (lba >= ctx->total_lbas) {
                    ctx->skipped_records++;
                    break;
                }
                ret = ftl_dump_rebuild_apply_raw(ctx, lba, entry->ppn_raw,
                                                 entry->sequence);
                if (ret != HFSSS_OK && ret != HFSSS_ERR_AGAIN) {
                    return ret;
                }
                break;
            case FTL_DUMP_MAP_TRIMMED:
                if (lba >= ctx->total_lbas) {
                    ctx->skipped_records++;
                    break;
                }
                ret = ftl_dump_rebuild_apply_raw(ctx, lba, 0,
                                                 entry->sequence);
                if (ret != HFSSS_OK && ret != HFSSS_ERR_AGAIN) {
                    return ret;
                }
                break;
            default:
                return HFSSS_ERR_INVAL;
            }
        }
    }

    return HFSSS_OK;
}

int ftl_dump_rebuild_apply_map_log(struct ftl_dump_rebuild_ctx *ctx,
                                   const struct ftl_dump_map_log_record *records,
                                   u64 count)
{
    if (!ctx || !ctx->initialized || (!records && count != 0)) {
        return HFSSS_ERR_INVAL;
    }

    for (u64 i = 0; i < count; i++) {
        const struct ftl_dump_map_log_record *record = &records[i];
        u32 op_count = record->count ? record->count : 1;
        int ret;

        if (record->lba >= ctx->total_lbas) {
            ctx->skipped_records++;
            continue;
        }

        switch (record->op) {
        case FTL_DUMP_LOG_WRITE:
            ret = ftl_dump_rebuild_apply_raw(ctx, record->lba,
                                             record->new_ppn_raw,
                                             record->sequence);
            if (ret != HFSSS_OK && ret != HFSSS_ERR_AGAIN) {
                return ret;
            }
            break;
        case FTL_DUMP_LOG_TRIM:
            ret = ftl_dump_rebuild_clear_range(ctx, record->lba, op_count,
                                               record->sequence);
            if (ret != HFSSS_OK) {
                return ret;
            }
            break;
        case FTL_DUMP_LOG_GC_REMAP: {
            struct ftl_dump_rebuild_entry *entry = &ctx->l2p[record->lba];
            bool can_remap = false;

            if (entry->valid && entry->ppn_raw == record->old_ppn_raw) {
                can_remap = true;
            } else if (!entry->valid &&
                       (record->flags & FTL_DUMP_LOG_FLAG_FORCE)) {
                can_remap = true;
            }

            if (!can_remap) {
                ctx->skipped_records++;
                break;
            }

            ret = ftl_dump_rebuild_apply_raw(ctx, record->lba,
                                             record->new_ppn_raw,
                                             record->sequence);
            if (ret != HFSSS_OK && ret != HFSSS_ERR_AGAIN) {
                return ret;
            }
            break;
        }
        case FTL_DUMP_LOG_GC_SKIP:
            ctx->skipped_records++;
            break;
        default:
            return HFSSS_ERR_INVAL;
        }
    }

    return HFSSS_OK;
}

int ftl_dump_rebuild_apply_sb_journal(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_sb_journal_record *records,
    u64 count)
{
    if (!ctx || !ctx->initialized || (!records && count != 0)) {
        return HFSSS_ERR_INVAL;
    }

    for (u64 i = 0; i < count; i++) {
        const struct ftl_dump_sb_journal_record *record = &records[i];
        u32 op_len = record->length ? record->length : 1;
        int ret;

        if (record->lba >= ctx->total_lbas) {
            ctx->skipped_records++;
            continue;
        }

        switch (record->op) {
        case FTL_DUMP_JOURNAL_WRITE:
            for (u32 j = 0; j < op_len; j++) {
                u64 lba = record->lba + j;

                if (lba < record->lba || lba >= ctx->total_lbas) {
                    ctx->skipped_records++;
                    continue;
                }
                ret = ftl_dump_rebuild_apply_raw(ctx, lba,
                                                 record->ppn_raw + j,
                                                 record->sequence);
                if (ret != HFSSS_OK && ret != HFSSS_ERR_AGAIN) {
                    return ret;
                }
            }
            break;
        case FTL_DUMP_JOURNAL_TRIM:
        case FTL_DUMP_JOURNAL_TRIM_RANGE:
            ret = ftl_dump_rebuild_clear_range(ctx, record->lba, op_len,
                                               record->sequence);
            if (ret != HFSSS_OK) {
                return ret;
            }
            break;
        default:
            return HFSSS_ERR_INVAL;
        }
    }

    return HFSSS_OK;
}

int ftl_dump_rebuild_force_set(struct ftl_dump_rebuild_ctx *ctx,
                               u64 lba, u64 ppn_raw, u64 sequence)
{
    int ret;

    if (!ctx || !ctx->initialized || lba >= ctx->total_lbas) {
        return HFSSS_ERR_INVAL;
    }

    ret = ftl_dump_rebuild_apply_raw(ctx, lba, ppn_raw, sequence);
    return ret == HFSSS_ERR_AGAIN ? HFSSS_OK : ret;
}

int ftl_dump_rebuild_apply_trim_bitmap(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_trim_bitmap_header *hdr,
    const u64 *bitmap_words,
    u64 word_count)
{
    if (!ctx || !ctx->initialized || !hdr ||
        (!bitmap_words && word_count != 0)) {
        return HFSSS_ERR_INVAL;
    }
    if (hdr->word_bits != 64 || hdr->bit_count > hdr->lba_count) {
        return HFSSS_ERR_INVAL;
    }
    if (hdr->bit_count > word_count * 64) {
        return HFSSS_ERR_INVAL;
    }

    for (u64 bit = 0; bit < hdr->bit_count; bit++) {
        u64 word = bit / 64;
        u64 mask = 1ULL << (bit % 64);
        u64 lba;
        struct ftl_dump_rebuild_entry *entry;
        int ret;

        if ((bitmap_words[word] & mask) == 0) {
            continue;
        }

        lba = hdr->base_lba + bit;
        if (lba < hdr->base_lba || lba >= ctx->total_lbas) {
            ctx->skipped_records++;
            continue;
        }

        entry = &ctx->l2p[lba];
        if (entry->sequence > hdr->bitmap_epoch) {
            continue;
        }

        ret = ftl_dump_rebuild_apply_raw(ctx, lba, 0, hdr->bitmap_epoch);
        if (ret != HFSSS_OK && ret != HFSSS_ERR_AGAIN) {
            return ret;
        }
    }

    return HFSSS_OK;
}

int ftl_dump_rebuild_apply_trim_ranges(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_trim_range_record *records,
    u64 count)
{
    if (!ctx || !ctx->initialized || (!records && count != 0)) {
        return HFSSS_ERR_INVAL;
    }

    for (u64 i = 0; i < count; i++) {
        int ret;

        if (records[i].length == 0) {
            return HFSSS_ERR_INVAL;
        }

        ret = ftl_dump_rebuild_clear_range(ctx, records[i].start_lba,
                                           records[i].length,
                                           records[i].sequence);
        if (ret != HFSSS_OK) {
            return ret;
        }
    }

    return HFSSS_OK;
}

int ftl_dump_rebuild_p2l(struct ftl_dump_rebuild_ctx *ctx)
{
    u64 target;

    if (!ctx || !ctx->initialized) {
        return HFSSS_ERR_INVAL;
    }

    free(ctx->p2l);
    ctx->p2l = NULL;
    ctx->p2l_capacity = 0;
    ctx->p2l_entries = 0;
    ctx->p2l_collisions = 0;

    target = ctx->total_lbas > (U64_MAX / 2) ? ctx->total_lbas
                                             : ctx->total_lbas * 2;
    ctx->p2l_capacity = ftl_dump_next_pow2(target);
    ctx->p2l = calloc((size_t)ctx->p2l_capacity, sizeof(*ctx->p2l));
    if (!ctx->p2l) {
        ctx->p2l_capacity = 0;
        return HFSSS_ERR_NOMEM;
    }

    for (u64 lba = 0; lba < ctx->total_lbas; lba++) {
        int ret;

        if (!ctx->l2p[lba].valid) {
            continue;
        }

        ret = ftl_dump_p2l_insert(ctx, ctx->l2p[lba].ppn_raw, lba);
        if (ret != HFSSS_OK) {
            return ret;
        }
    }

    return HFSSS_OK;
}

int ftl_dump_rebuild_p2l_lookup(struct ftl_dump_rebuild_ctx *ctx,
                                u64 ppn_raw, u64 *lba_out)
{
    u64 start;

    if (!ctx || !ctx->initialized || !ctx->p2l || !lba_out ||
        ctx->p2l_capacity == 0) {
        return HFSSS_ERR_INVAL;
    }

    start = ppn_raw & (ctx->p2l_capacity - 1);
    for (u64 i = 0; i < ctx->p2l_capacity; i++) {
        u64 idx = (start + i) & (ctx->p2l_capacity - 1);
        struct ftl_dump_p2l_entry *entry = &ctx->p2l[idx];

        if (!entry->valid) {
            return HFSSS_ERR_NOENT;
        }
        if (entry->ppn_raw == ppn_raw) {
            *lba_out = entry->lba;
            return HFSSS_OK;
        }
    }

    return HFSSS_ERR_NOENT;
}

int ftl_dump_rebuild_compare_p2l_debug(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_p2l_debug_record *records,
    u64 count,
    struct ftl_dump_rebuild_report *report)
{
    int ret;

    if (!ctx || !ctx->initialized || (!records && count != 0) || !report) {
        return HFSSS_ERR_INVAL;
    }
    if (!ctx->p2l) {
        ret = ftl_dump_rebuild_p2l(ctx);
        if (ret != HFSSS_OK) {
            return ret;
        }
    }

    ret = ftl_dump_rebuild_fill_report(ctx, report);
    if (ret != HFSSS_OK) {
        return ret;
    }

    for (u64 i = 0; i < count; i++) {
        u64 lba = 0;

        ret = ftl_dump_rebuild_p2l_lookup(ctx, records[i].ppn_raw, &lba);
        if (ret != HFSSS_OK || lba != records[i].lba) {
            report->p2l_debug_mismatches++;
        }
    }

    return HFSSS_OK;
}

int ftl_dump_rebuild_report_json(const struct ftl_dump_rebuild_report *report,
                                 char *buf, u64 buf_len)
{
    int n;

    if (!report || !buf || buf_len == 0) {
        return HFSSS_ERR_INVAL;
    }

    n = snprintf(buf, (size_t)buf_len,
                 "{\n"
                 "  \"l2p_valid\": %llu,\n"
                 "  \"l2p_trimmed\": %llu,\n"
                 "  \"applied_records\": %llu,\n"
                 "  \"skipped_records\": %llu,\n"
                 "  \"p2l_entries\": %llu,\n"
                 "  \"p2l_collisions\": %llu,\n"
                 "  \"p2l_debug_mismatches\": %llu,\n"
                 "  \"crc_failures\": %llu\n"
                 "}\n",
                 (unsigned long long)report->l2p_valid,
                 (unsigned long long)report->l2p_trimmed,
                 (unsigned long long)report->applied_records,
                 (unsigned long long)report->skipped_records,
                 (unsigned long long)report->p2l_entries,
                 (unsigned long long)report->p2l_collisions,
                 (unsigned long long)report->p2l_debug_mismatches,
                 (unsigned long long)report->crc_failures);
    if (n < 0 || (u64)n >= buf_len) {
        return HFSSS_ERR_NOSPC;
    }

    return HFSSS_OK;
}

int ftl_dump_live_to_buffer(struct ftl_ctx *ctx, u32 flags,
                            struct ftl_dump_buffer *out)
{
    struct ftl_dump_l2p_record *records;
    struct ftl_dump_file_header hdr;
    struct ftl_dump_section_header sh;
    u64 record_count = 0;
    u64 payload_len;
    u64 section_len = 0;
    u64 total_len;
    u64 snapshot_seq = 0;
    int ret;

    if (!ctx || !ctx->initialized || !out) {
        return HFSSS_ERR_INVAL;
    }
    if (!(flags & FTL_DUMP_INCLUDE_L2P)) {
        return HFSSS_ERR_NOTSUPP;
    }
    if (ctx->config.total_lbas > FTL_DUMP_MAX_LEGACY_FLAT_L2P_LBAS) {
        return HFSSS_ERR_NOTSUPP;
    }

    memset(out, 0, sizeof(*out));
    records = calloc((size_t)ctx->config.total_lbas, sizeof(*records));
    if (!records) {
        return HFSSS_ERR_NOMEM;
    }

    mutex_lock(&ctx->lock, 0);
    snapshot_seq = ctx->map_log.next_seq;
    for (u64 lba = 0; lba < ctx->mapping.l2p_size; lba++) {
        if (!ctx->mapping.l2p_table[lba].valid) {
            continue;
        }
        records[record_count].lba = lba;
        records[record_count].ppn_raw = ctx->mapping.l2p_table[lba].ppn.raw;
        records[record_count].sequence = snapshot_seq;
        records[record_count].flags = FTL_DUMP_L2P_FLAG_VALID;
        record_count++;
    }
    mutex_unlock(&ctx->lock);

    payload_len = record_count * sizeof(*records);
    total_len = sizeof(hdr) + sizeof(sh) + payload_len;
    out->data = calloc(1, (size_t)total_len);
    if (!out->data) {
        free(records);
        return HFSSS_ERR_NOMEM;
    }
    out->cap = total_len;

    ret = ftl_dump_header_init(&hdr, ctx->config.total_lbas,
                               ctx->config.page_size, snapshot_seq);
    if (ret != HFSSS_OK) {
        free(records);
        ftl_dump_buffer_cleanup(out);
        return ret;
    }
    hdr.section_count = 1;
    hdr.flags = flags;

    ret = ftl_dump_write_section_to_mem(out->data + sizeof(hdr),
                                        total_len - sizeof(hdr),
                                        FTL_DUMP_SECTION_L2P_FLAT,
                                        records, payload_len,
                                        snapshot_seq, snapshot_seq,
                                        &sh, &section_len);
    free(records);
    if (ret != HFSSS_OK) {
        ftl_dump_buffer_cleanup(out);
        return ret;
    }

    memcpy(&sh, out->data + sizeof(hdr), sizeof(sh));
    sh.record_count = record_count;
    memcpy(out->data + sizeof(hdr), &sh, sizeof(sh));

    hdr.header_crc32 = ftl_dump_file_header_crc(&hdr);
    memcpy(out->data, &hdr, sizeof(hdr));
    out->len = sizeof(hdr) + section_len;
    return HFSSS_OK;
}

static int ftl_dump_rebuild_apply_section_payload(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_section_header *sh,
    const u8 *payload,
    struct ftl_dump_map_dir_record **map_dirs,
    u64 *map_dir_count)
{
    switch ((enum ftl_dump_section_type)sh->type) {
    case FTL_DUMP_SECTION_L2P_FLAT:
        if (sh->length % sizeof(struct ftl_dump_l2p_record) != 0) {
            return HFSSS_ERR_INVAL;
        }
        return ftl_dump_rebuild_apply_l2p_records(
            ctx, (const struct ftl_dump_l2p_record *)payload,
            sh->length / sizeof(struct ftl_dump_l2p_record));
    case FTL_DUMP_SECTION_MAP_DIRECTORY:
        if (sh->length % sizeof(struct ftl_dump_map_dir_record) != 0) {
            return HFSSS_ERR_INVAL;
        }

        free(*map_dirs);
        *map_dirs = NULL;
        *map_dir_count = sh->length / sizeof(struct ftl_dump_map_dir_record);
        if (*map_dir_count == 0) {
            return HFSSS_OK;
        }

        *map_dirs = malloc((size_t)sh->length);
        if (!*map_dirs) {
            *map_dir_count = 0;
            return HFSSS_ERR_NOMEM;
        }
        memcpy(*map_dirs, payload, (size_t)sh->length);
        return HFSSS_OK;
    case FTL_DUMP_SECTION_MAP_PAGE:
        if (sh->length % sizeof(struct ftl_dump_map_page_record) != 0) {
            return HFSSS_ERR_INVAL;
        }
        return ftl_dump_rebuild_apply_map_pages(
            ctx, *map_dirs, *map_dir_count,
            (const struct ftl_dump_map_page_record *)payload,
            sh->length / sizeof(struct ftl_dump_map_page_record));
    case FTL_DUMP_SECTION_MAP_LOG:
        if (sh->length % sizeof(struct ftl_dump_map_log_record) != 0) {
            return HFSSS_ERR_INVAL;
        }
        return ftl_dump_rebuild_apply_map_log(
            ctx, (const struct ftl_dump_map_log_record *)payload,
            sh->length / sizeof(struct ftl_dump_map_log_record));
    case FTL_DUMP_SECTION_SB_JOURNAL:
        if (sh->length % sizeof(struct ftl_dump_sb_journal_record) != 0) {
            return HFSSS_ERR_INVAL;
        }
        return ftl_dump_rebuild_apply_sb_journal(
            ctx, (const struct ftl_dump_sb_journal_record *)payload,
            sh->length / sizeof(struct ftl_dump_sb_journal_record));
    case FTL_DUMP_SECTION_TRIM_BITMAP: {
        const struct ftl_dump_trim_bitmap_header *trim_hdr;
        const u64 *words;
        u64 words_len;

        if (sh->length < sizeof(*trim_hdr)) {
            return HFSSS_ERR_INVAL;
        }
        words_len = sh->length - sizeof(*trim_hdr);
        if (words_len % sizeof(*words) != 0) {
            return HFSSS_ERR_INVAL;
        }

        trim_hdr = (const struct ftl_dump_trim_bitmap_header *)payload;
        words = (const u64 *)(payload + sizeof(*trim_hdr));
        return ftl_dump_rebuild_apply_trim_bitmap(
            ctx, trim_hdr, words, words_len / sizeof(*words));
    }
    case FTL_DUMP_SECTION_TRIM_RANGE_LOG:
        if (sh->length % sizeof(struct ftl_dump_trim_range_record) != 0) {
            return HFSSS_ERR_INVAL;
        }
        return ftl_dump_rebuild_apply_trim_ranges(
            ctx, (const struct ftl_dump_trim_range_record *)payload,
            sh->length / sizeof(struct ftl_dump_trim_range_record));
    default:
        return HFSSS_OK;
    }
}

int ftl_dump_rebuild_from_buffer(struct ftl_dump_rebuild_ctx *ctx,
                                 const u8 *data, u64 len)
{
    struct ftl_dump_file_header hdr;
    struct ftl_dump_map_dir_record *map_dirs = NULL;
    u64 map_dir_count = 0;
    u64 pos;
    int ret;

    if (!ctx || !data) {
        return HFSSS_ERR_INVAL;
    }

    ret = ftl_dump_validate_file_header(data, len, &hdr);
    if (ret != HFSSS_OK) {
        return ret;
    }

    if (ctx->initialized) {
        ftl_dump_rebuild_cleanup(ctx);
    }
    ret = ftl_dump_rebuild_init(ctx, hdr.total_lbas);
    if (ret != HFSSS_OK) {
        return ret;
    }

    pos = hdr.header_size;
    for (u32 i = 0; i < hdr.section_count; i++) {
        struct ftl_dump_section_header sh;
        const u8 *section;
        const u8 *payload;
        u64 section_total;

        if (pos >= len) {
            free(map_dirs);
            ftl_dump_rebuild_cleanup(ctx);
            return HFSSS_ERR_INVAL;
        }

        section = data + pos;
        ret = ftl_dump_validate_section(section, len - pos, &sh);
        if (ret != HFSSS_OK) {
            free(map_dirs);
            ftl_dump_rebuild_cleanup(ctx);
            return ret;
        }
        payload = section + sh.offset;

        ret = ftl_dump_rebuild_apply_section_payload(
            ctx, &sh, payload, &map_dirs, &map_dir_count);
        if (ret != HFSSS_OK) {
            free(map_dirs);
            ftl_dump_rebuild_cleanup(ctx);
            return ret;
        }

        section_total = sh.offset + sh.length;
        if (section_total > len - pos) {
            free(map_dirs);
            ftl_dump_rebuild_cleanup(ctx);
            return HFSSS_ERR_INVAL;
        }
        pos += section_total;
    }

    free(map_dirs);
    return HFSSS_OK;
}

void ftl_dump_buffer_cleanup(struct ftl_dump_buffer *buf)
{
    if (!buf) {
        return;
    }

    free(buf->data);
    memset(buf, 0, sizeof(*buf));
}

int ftl_dump_rebuild_lookup(struct ftl_dump_rebuild_ctx *ctx,
                            u64 lba, union ppn *ppn_out)
{
    struct ftl_dump_rebuild_entry *entry;

    if (!ctx || !ctx->initialized || !ppn_out || lba >= ctx->total_lbas) {
        return HFSSS_ERR_INVAL;
    }

    entry = &ctx->l2p[lba];
    if (!entry->valid) {
        return HFSSS_ERR_NOENT;
    }

    ppn_out->raw = entry->ppn_raw;
    return HFSSS_OK;
}
