#ifndef __HFSSS_FTL_DUMP_H
#define __HFSSS_FTL_DUMP_H

#include "common/common.h"
#include "ftl/mapping.h"

#define FTL_DUMP_MAGIC   0x44505446u
#define FTL_DUMP_VERSION 1u
#define FTL_DUMP_MAP_PAGE_ENTRIES 512u

struct ftl_ctx;

enum ftl_dump_section_type {
    FTL_DUMP_SECTION_MANIFEST = 1,
    FTL_DUMP_SECTION_L2P_FLAT = 2,
    FTL_DUMP_SECTION_MAP_DIRECTORY = 3,
    FTL_DUMP_SECTION_MAP_PAGE = 4,
    FTL_DUMP_SECTION_MAP_LOG = 5,
    FTL_DUMP_SECTION_SB_JOURNAL = 6,
    FTL_DUMP_SECTION_TRIM_BITMAP = 7,
    FTL_DUMP_SECTION_TRIM_RANGE_LOG = 8,
    FTL_DUMP_SECTION_P2L_DEBUG = 9,
    FTL_DUMP_SECTION_SUMMARY = 10,
};

struct ftl_dump_section_header {
    u32 type;
    u32 version;
    u64 offset;
    u64 length;
    u64 record_count;
    u64 base_sequence;
    u64 end_sequence;
    u32 crc32;
    u32 flags;
};

struct ftl_dump_file_header {
    u32 magic;
    u32 version;
    u32 header_size;
    u32 section_count;
    u64 created_ns;
    u64 total_lbas;
    u64 page_size;
    u64 snapshot_sequence;
    u32 flags;
    u32 header_crc32;
};

struct ftl_dump_l2p_record {
    u64 lba;
    u64 ppn_raw;
    u64 sequence;
    u32 flags;
    u32 reserved;
};

enum ftl_dump_l2p_flags {
    FTL_DUMP_L2P_FLAG_VALID = 1u << 0,
};

enum ftl_dump_map_entry_state {
    FTL_DUMP_MAP_EMPTY = 0,
    FTL_DUMP_MAP_PRESENT = 1,
    FTL_DUMP_MAP_TRIMMED = 2,
};

struct ftl_dump_map_dir_record {
    u64 map_page_id;
    u64 base_lba;
    u32 entry_count;
    u64 sequence;
};

struct ftl_dump_map_page_entry {
    u16 lba_delta;
    u8 state;
    u8 reserved;
    u64 ppn_raw;
    u64 sequence;
};

struct ftl_dump_map_page_record {
    u64 map_page_id;
    u64 base_lba;
    u32 entry_count;
    struct ftl_dump_map_page_entry entries[FTL_DUMP_MAP_PAGE_ENTRIES];
};

enum ftl_dump_log_op {
    FTL_DUMP_LOG_WRITE = 1,
    FTL_DUMP_LOG_TRIM = 2,
    FTL_DUMP_LOG_GC_REMAP = 3,
    FTL_DUMP_LOG_GC_SKIP = 4,
};

enum ftl_dump_log_flags {
    FTL_DUMP_LOG_FLAG_FORCE = 1u << 0,
};

struct ftl_dump_map_log_record {
    u64 sequence;
    enum ftl_dump_log_op op;
    u64 lba;
    u32 count;
    u64 old_ppn_raw;
    u64 new_ppn_raw;
    u32 stream_id;
    u32 flags;
    u64 dsb_id;
};

enum ftl_dump_journal_op {
    FTL_DUMP_JOURNAL_WRITE = 1,
    FTL_DUMP_JOURNAL_TRIM = 2,
    FTL_DUMP_JOURNAL_TRIM_RANGE = 3,
};

struct ftl_dump_sb_journal_record {
    u64 sequence;
    enum ftl_dump_journal_op op;
    u64 lba;
    u64 ppn_raw;
    u32 length;
    u32 flags;
};

struct ftl_dump_trim_bitmap_header {
    u64 base_lba;
    u64 lba_count;
    u64 bitmap_epoch;
    u64 bit_count;
    u32 word_bits;
    u32 flags;
};

struct ftl_dump_trim_range_record {
    u64 sequence;
    u64 start_lba;
    u64 length;
    u32 flags;
};

struct ftl_dump_rebuild_entry {
    u64 ppn_raw;
    u64 sequence;
    bool valid;
};

struct ftl_dump_p2l_entry {
    u64 ppn_raw;
    u64 lba;
    bool valid;
};

struct ftl_dump_p2l_debug_record {
    u64 ppn_raw;
    u64 lba;
    u64 sequence;
    u32 flags;
};

struct ftl_dump_rebuild_report {
    u64 l2p_valid;
    u64 l2p_trimmed;
    u64 applied_records;
    u64 skipped_records;
    u64 p2l_entries;
    u64 p2l_collisions;
    u64 p2l_debug_mismatches;
    u64 crc_failures;
};

enum ftl_dump_flags {
    FTL_DUMP_INCLUDE_L2P = 1u << 0,
    FTL_DUMP_INCLUDE_MULTI_LEVEL_MAP = 1u << 1,
    FTL_DUMP_INCLUDE_MAP_LOG = 1u << 2,
    FTL_DUMP_INCLUDE_SB_JOURNAL = 1u << 3,
    FTL_DUMP_INCLUDE_TRIM = 1u << 4,
    FTL_DUMP_INCLUDE_P2L_DEBUG = 1u << 5,
};

struct ftl_dump_buffer {
    u8 *data;
    u64 len;
    u64 cap;
};

struct ftl_dump_rebuild_ctx {
    struct ftl_dump_rebuild_entry *l2p;
    struct ftl_dump_p2l_entry *p2l;
    u64 total_lbas;
    u64 p2l_capacity;
    u64 p2l_entries;
    u64 p2l_collisions;
    u64 applied_records;
    u64 skipped_records;
    bool initialized;
};

int ftl_dump_header_init(struct ftl_dump_file_header *hdr,
                         u64 total_lbas, u64 page_size,
                         u64 snapshot_sequence);
int ftl_dump_section_crc(const void *data, u64 len, u32 *crc_out);
int ftl_dump_write_section_to_mem(u8 *dst, u64 dst_len,
                                  enum ftl_dump_section_type type,
                                  const void *payload, u64 payload_len,
                                  u64 base_sequence, u64 end_sequence,
                                  struct ftl_dump_section_header *out_hdr,
                                  u64 *written_out);
int ftl_dump_validate_section(const u8 *src, u64 src_len,
                              struct ftl_dump_section_header *hdr_out);
int ftl_dump_rebuild_init(struct ftl_dump_rebuild_ctx *ctx, u64 total_lbas);
void ftl_dump_rebuild_cleanup(struct ftl_dump_rebuild_ctx *ctx);
int ftl_dump_rebuild_apply_l2p_records(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_l2p_record *records,
    u64 count);
int ftl_dump_rebuild_apply_map_pages(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_map_dir_record *dirs,
    u64 dir_count,
    const struct ftl_dump_map_page_record *pages,
    u64 page_count);
int ftl_dump_rebuild_apply_map_log(struct ftl_dump_rebuild_ctx *ctx,
                                   const struct ftl_dump_map_log_record *records,
                                   u64 count);
int ftl_dump_rebuild_apply_sb_journal(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_sb_journal_record *records,
    u64 count);

/*
 * Test/helper setter that preserves rebuild sequence ordering. "Force" means
 * stale-record suppression: an older sequence is treated as a non-fatal no-op,
 * not as permission to overwrite newer rebuilt state.
 */
int ftl_dump_rebuild_force_set(struct ftl_dump_rebuild_ctx *ctx,
                               u64 lba, u64 ppn_raw, u64 sequence);
int ftl_dump_rebuild_apply_trim_bitmap(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_trim_bitmap_header *hdr,
    const u64 *bitmap_words,
    u64 word_count);
int ftl_dump_rebuild_apply_trim_ranges(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_trim_range_record *records,
    u64 count);
int ftl_dump_rebuild_p2l(struct ftl_dump_rebuild_ctx *ctx);
int ftl_dump_rebuild_p2l_lookup(struct ftl_dump_rebuild_ctx *ctx,
                                u64 ppn_raw, u64 *lba_out);
int ftl_dump_rebuild_compare_p2l_debug(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_p2l_debug_record *records,
    u64 count,
    struct ftl_dump_rebuild_report *report);
int ftl_dump_rebuild_report_json(const struct ftl_dump_rebuild_report *report,
                                 char *buf, u64 buf_len);

/*
 * Non-invasive live dump snapshot. Version 1 supports the legacy flat-L2P
 * snapshot path for small simulator configs only; large configs return
 * HFSSS_ERR_NOTSUPP until the multi-level map snapshot path is wired as the
 * scalable replacement.
 */
int ftl_dump_live_to_buffer(struct ftl_ctx *ctx, u32 flags,
                            struct ftl_dump_buffer *out);
int ftl_dump_rebuild_from_buffer(struct ftl_dump_rebuild_ctx *ctx,
                                 const u8 *data, u64 len);
void ftl_dump_buffer_cleanup(struct ftl_dump_buffer *buf);
int ftl_dump_rebuild_lookup(struct ftl_dump_rebuild_ctx *ctx,
                            u64 lba, union ppn *ppn_out);

#endif /* __HFSSS_FTL_DUMP_H */
