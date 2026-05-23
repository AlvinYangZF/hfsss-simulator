#ifndef __HFSSS_SUPERBLOCK_H
#define __HFSSS_SUPERBLOCK_H

#include "common/common.h"
#include "ftl/mapping.h"
#include "ftl/block.h"
#include "hal/hal.h"

/* Magic numbers */
#define SB_HEADER_MAGIC  0x53425F48U  /* "SB_H" */
#define SB_CKPT_MAGIC    0x434B5054U  /* "CKPT" */
#define SB_JRNL_MAGIC    0x4A524E4CU  /* "JRNL" */
#define SB_MAX_BLOCKS    8
#define SB_CKPT_FORMAT_V1 1U
#define SB_CKPT_FORMAT_V2 2U

/* Superblock page types */
enum sb_page_type {
    SB_PAGE_HEADER    = 0,
    SB_PAGE_CKPT_DATA = 1,
    SB_PAGE_JRNL_DATA = 2,
    SB_PAGE_CKPT_END  = 3,
    SB_PAGE_DSB_DATA  = 4,
    SB_PAGE_DSB_END   = 5,
};

/* Per-page header (32 bytes, at start of each superblock page) */
struct sb_page_header {
    u32 magic;
    u32 page_type;       /* enum sb_page_type */
    u64 sequence;        /* monotonic sequence number */
    u32 page_index;      /* page offset within this logical unit */
    u32 total_pages;     /* total pages in this checkpoint/journal segment */
    u32 crc32;           /* CRC of the data portion (after this header) */
    u32 reserved;
};

/* L2P checkpoint entry (16 bytes) */
struct ckpt_entry {
    u64 lba;
    u64 ppn_raw;
};

struct sb_checkpoint_manifest {
    u32 format_version;
    u32 flags;
    u64 ckpt_sequence;
    u64 l2p_entry_count;
    u64 dsb_record_count;
    u64 journal_entry_count;
};

struct dsb_ckpt_record {
    u64 id;
    u32 state;
    u32 member_count;
    u32 data_member_count;
    u32 parity_member_count;
    u32 write_row;
    u32 write_member;
    u32 pages_per_member;
    u64 valid_pages;
    u64 invalid_pages;
    u64 erase_count_min;
    u64 erase_count_max;
    u64 last_write_ts;
};

struct dsb_member_ckpt_record {
    u64 dsb_id;
    u32 member_index;
    u32 lane_id;
    u32 channel;
    u32 chip;
    u32 die;
    u32 plane;
    u32 block_id;
    u32 active;
    u32 parity;
};

/* Journal operation types */
enum journal_op {
    JRNL_OP_WRITE      = 1,
    JRNL_OP_TRIM       = 2,
    JRNL_OP_TRIM_RANGE = 3,
};

/* Journal entry (48 bytes) */
struct journal_entry {
    u32 op;              /* enum journal_op */
    u32 flags;
    u64 lba;
    u64 ppn_raw;         /* new PPN for write; 0 for trim */
    u64 sequence;        /* monotonic within journal */
    u64 length;          /* entry count for range operations */
    u64 dsb_id;          /* owner hint for DSB-aware replay */
};

/* Physical location of a superblock */
struct sb_block_loc {
    u32 channel;
    u32 chip;
    u32 die;
    u32 plane;
    u32 block_id;
};

/* Superblock manager context */
struct superblock_ctx {
    struct sb_block_loc blocks[SB_MAX_BLOCKS];
    u32 block_count;

    u32 active_block_idx;
    u32 current_page;

    u64 ckpt_sequence;
    u64 journal_sequence;
    u32 journal_entry_count;
    u32 journal_trigger;

    u8 *page_buf;
    u32 buf_used;

    u32 page_size;
    u32 pages_per_block;

    struct hal_ctx *hal;
    bool initialized;
};

/* Forward declaration to avoid circular include with ftl/ftl.h */
struct ftl_config;
struct ftl_dsb_mgr;

/* API */
int sb_init(struct superblock_ctx *sb, struct block_mgr *mgr,
            struct hal_ctx *hal, struct ftl_config *config);
void sb_cleanup(struct superblock_ctx *sb);

int sb_checkpoint_write(struct superblock_ctx *sb, struct mapping_ctx *mapping);
int sb_checkpoint_write_ex(struct superblock_ctx *sb,
                           struct mapping_ctx *mapping,
                           struct ftl_dsb_mgr *dsb_mgr);
int sb_checkpoint_read(struct superblock_ctx *sb, struct mapping_ctx *mapping);
int sb_checkpoint_read_ex(struct superblock_ctx *sb,
                          struct mapping_ctx *mapping,
                          struct ftl_dsb_mgr *dsb_mgr);

int sb_journal_append(struct superblock_ctx *sb, enum journal_op op, u64 lba, u64 ppn_raw);
int sb_journal_append_range(struct superblock_ctx *sb, enum journal_op op,
                            u64 lba, u64 ppn_raw, u64 length, u64 dsb_id);
int sb_journal_flush(struct superblock_ctx *sb);
int sb_journal_replay(struct superblock_ctx *sb, struct mapping_ctx *mapping);

int sb_recover(struct superblock_ctx *sb, struct mapping_ctx *mapping, struct block_mgr *mgr);
int sb_recover_ex(struct superblock_ctx *sb, struct mapping_ctx *mapping,
                  struct block_mgr *mgr, struct ftl_dsb_mgr *dsb_mgr);
bool sb_has_valid_checkpoint(struct superblock_ctx *sb);

#endif /* __HFSSS_SUPERBLOCK_H */
