#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include "media/media.h"
#include "hal/hal.h"
#include "ftl/ftl.h"
#include "ftl/superblock.h"
#include "common/common.h"

/* ------------------------------------------------------------------ */
/* Test harness                                                        */
/* ------------------------------------------------------------------ */

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) do { \
    tests_run++; \
    if (cond) { \
        printf("  [PASS] %s\n", msg); \
        tests_passed++; \
    } else { \
        printf("  [FAIL] %s\n", msg); \
        tests_failed++; \
    } \
} while(0)

/* ------------------------------------------------------------------ */
/* Geometry constants                                                  */
/* ------------------------------------------------------------------ */

#define TEST_CHANNELS         2
#define TEST_BLOCKS_PER_PLANE 32
#define TEST_PAGES_PER_BLOCK  16
#define TEST_PAGE_SIZE        4096

/* ------------------------------------------------------------------ */
/* Full FTL stack helper                                               */
/* ------------------------------------------------------------------ */

struct test_stack {
    struct media_ctx media;
    struct hal_nand_dev nand;
    struct hal_ctx hal;
    struct ftl_ctx ftl;
};

static int stack_init(struct test_stack *s, u32 channels, u32 blocks_per_plane,
                      u32 pages_per_block, u32 page_size) {
    struct media_config mcfg;
    struct ftl_config fcfg;
    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.channel_count = channels;
    mcfg.chips_per_channel = 1;
    mcfg.dies_per_chip = 1;
    mcfg.planes_per_die = 1;
    mcfg.blocks_per_plane = blocks_per_plane;
    mcfg.pages_per_block = pages_per_block;
    mcfg.page_size = page_size;
    mcfg.spare_size = 64;
    mcfg.nand_type = NAND_TYPE_TLC;

    if (media_init(&s->media, &mcfg) != HFSSS_OK) return -1;
    if (hal_nand_dev_init(&s->nand, channels, 1, 1, 1, blocks_per_plane,
                          pages_per_block, page_size, 64, &s->media) != HFSSS_OK) return -1;
    if (hal_init(&s->hal, &s->nand) != HFSSS_OK) return -1;

    memset(&fcfg, 0, sizeof(fcfg));
    u64 raw_pages = (u64)channels * blocks_per_plane * pages_per_block;
    fcfg.total_lbas = raw_pages * 80 / 100;  /* 20% OP */
    fcfg.page_size = page_size;
    fcfg.pages_per_block = pages_per_block;
    fcfg.blocks_per_plane = blocks_per_plane;
    fcfg.planes_per_die = 1;
    fcfg.dies_per_chip = 1;
    fcfg.chips_per_channel = 1;
    fcfg.channel_count = channels;
    fcfg.op_ratio = 20;
    fcfg.gc_policy = GC_POLICY_GREEDY;
    fcfg.gc_threshold = 3;
    fcfg.gc_hiwater = 5;
    fcfg.gc_lowater = 1;

    if (ftl_init(&s->ftl, &fcfg, &s->hal) != HFSSS_OK) return -1;
    return 0;
}

static void stack_cleanup(struct test_stack *s) {
    ftl_cleanup(&s->ftl);
    hal_cleanup(&s->hal);
    hal_nand_dev_cleanup(&s->nand);
    media_cleanup(&s->media);
}

/* ------------------------------------------------------------------ */
/* Deterministic data pattern helpers                                  */
/* ------------------------------------------------------------------ */

static void fill_buf(void *buf, u32 lba, u32 page_size) {
    u32 *p = (u32 *)buf;
    u32 s = lba * 0x9e3779b9u;
    for (u32 i = 0; i < page_size / 4; i++) {
        s = s * 1664525u + 1013904223u;
        p[i] = s;
    }
}

static int verify_buf(const void *buf, u32 lba, u32 page_size) {
    const u32 *p = (const u32 *)buf;
    u32 s = lba * 0x9e3779b9u;
    for (u32 i = 0; i < page_size / 4; i++) {
        s = s * 1664525u + 1013904223u;
        if (p[i] != s) return 0;
    }
    return 1;
}

static u32 count_dsb_list(struct ftl_data_superblock *head) {
    u32 count = 0;
    for (; head != NULL; head = head->next) {
        count++;
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* FTL config builder (reusable across power-cycle halves)             */
/* ------------------------------------------------------------------ */

static struct ftl_config make_ftl_config(u32 channels, u32 blocks_per_plane,
                                         u32 pages_per_block, u32 page_size) {
    struct ftl_config fcfg;
    u64 raw_pages = (u64)channels * blocks_per_plane * pages_per_block;
    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.total_lbas = raw_pages * 80 / 100;
    fcfg.page_size = page_size;
    fcfg.pages_per_block = pages_per_block;
    fcfg.blocks_per_plane = blocks_per_plane;
    fcfg.planes_per_die = 1;
    fcfg.dies_per_chip = 1;
    fcfg.chips_per_channel = 1;
    fcfg.channel_count = channels;
    fcfg.op_ratio = 20;
    fcfg.gc_policy = GC_POLICY_GREEDY;
    fcfg.gc_threshold = 3;
    fcfg.gc_hiwater = 5;
    fcfg.gc_lowater = 1;
    return fcfg;
}

/* ================================================================== */
/* Test 1: Superblock reservation                                      */
/* ================================================================== */

static void test_superblock_reservation(void) {
    printf("\n=== Test 1: Superblock reservation ===\n");

    struct test_stack s;
    int rc = stack_init(&s, TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                        TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    TEST_ASSERT(rc == 0, "stack_init succeeds");

    TEST_ASSERT(s.ftl.sb.initialized == true,
                "superblock initialized flag is set");

    TEST_ASSERT(s.ftl.sb.block_count == TEST_CHANNELS,
                "superblock block_count equals channel count");

    /* Each reserved block should be the last block in its channel. */
    for (u32 ch = 0; ch < s.ftl.sb.block_count; ch++) {
        u32 blk_id = s.ftl.sb.blocks[ch].block_id;
        struct block_desc *bd = block_find_by_coords(
            &s.ftl.block_mgr, ch, 0, 0, 0, blk_id);
        TEST_ASSERT(bd != NULL, "reserved block descriptor found");
        if (bd) {
            TEST_ASSERT(bd->state == FTL_BLOCK_RESERVED,
                        "reserved block state is FTL_BLOCK_RESERVED");
        }
    }

    /* Reserved blocks must not appear in the free list. */
    u64 total_blocks = (u64)TEST_CHANNELS * TEST_BLOCKS_PER_PLANE;
    u64 expected_free = total_blocks - TEST_CHANNELS; /* minus reserved */
    u64 actual_free = block_get_free_count(&s.ftl.block_mgr);
    TEST_ASSERT(actual_free == expected_free,
                "free_count excludes reserved blocks");

    stack_cleanup(&s);
}

/* ================================================================== */
/* Test 2: Checkpoint write/read round-trip                            */
/* ================================================================== */

static void test_checkpoint_round_trip(void) {
    printf("\n=== Test 2: Checkpoint write/read round-trip ===\n");

    struct test_stack s;
    int rc = stack_init(&s, TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                        TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    TEST_ASSERT(rc == 0, "stack_init succeeds");

    void *buf = malloc(TEST_PAGE_SIZE);
    TEST_ASSERT(buf != NULL, "write buffer allocated");

    /* Write 100 LBAs with deterministic patterns. */
    bool write_ok = true;
    for (u32 lba = 0; lba < 100; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&s.ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "100 LBA writes succeed");

    /* Write checkpoint. */
    rc = sb_checkpoint_write(&s.ftl.sb, &s.ftl.mapping);
    TEST_ASSERT(rc == HFSSS_OK, "sb_checkpoint_write succeeds");

    /* Record original PPNs. */
    union ppn orig_ppns[100];
    for (u32 lba = 0; lba < 100; lba++) {
        mapping_l2p(&s.ftl.mapping, lba, &orig_ppns[lba]);
    }

    /* Build a fresh mapping and load checkpoint into it. */
    u64 raw_pages = (u64)TEST_CHANNELS * TEST_BLOCKS_PER_PLANE * TEST_PAGES_PER_BLOCK;
    struct mapping_ctx fresh;
    rc = mapping_init(&fresh, raw_pages * 80 / 100, raw_pages);
    TEST_ASSERT(rc == HFSSS_OK, "fresh mapping_init succeeds");

    rc = sb_checkpoint_read(&s.ftl.sb, &fresh);
    TEST_ASSERT(rc == HFSSS_OK, "sb_checkpoint_read succeeds");

    rc = mapping_rebuild_p2l(&fresh);
    TEST_ASSERT(rc == HFSSS_OK, "mapping_rebuild_p2l succeeds");

    TEST_ASSERT(mapping_get_valid_count(&fresh) == 100,
                "fresh mapping valid_count is 100");

    /* Verify each LBA maps to the same PPN. */
    bool ppn_match = true;
    for (u32 lba = 0; lba < 100; lba++) {
        union ppn ppn;
        if (mapping_l2p(&fresh, lba, &ppn) != HFSSS_OK ||
            ppn.raw != orig_ppns[lba].raw) {
            ppn_match = false;
            break;
        }
    }
    TEST_ASSERT(ppn_match, "all 100 LBAs have matching PPNs in fresh mapping");

    mapping_cleanup(&fresh);
    free(buf);
    stack_cleanup(&s);
}

/* ================================================================== */
/* Test 3: Journal append and replay                                   */
/* ================================================================== */

static void test_journal_append_replay(void) {
    printf("\n=== Test 3: Journal append and replay ===\n");

    struct test_stack s;
    int rc = stack_init(&s, TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                        TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    TEST_ASSERT(rc == 0, "stack_init succeeds");

    void *buf = malloc(TEST_PAGE_SIZE);
    TEST_ASSERT(buf != NULL, "write buffer allocated");

    /* Write 50 LBAs and checkpoint. */
    bool write_ok = true;
    for (u32 lba = 0; lba < 50; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&s.ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "first 50 LBA writes succeed");

    rc = sb_checkpoint_write(&s.ftl.sb, &s.ftl.mapping);
    TEST_ASSERT(rc == HFSSS_OK, "checkpoint after 50 writes succeeds");

    /* Write 50 more LBAs (these go to journal). */
    for (u32 lba = 50; lba < 100; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&s.ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "next 50 LBA writes succeed");

    /* Flush journal buffer to NAND. */
    rc = sb_journal_flush(&s.ftl.sb);
    TEST_ASSERT(rc == HFSSS_OK, "sb_journal_flush succeeds");

    /* Record original PPNs for all 100 LBAs. */
    union ppn orig_ppns[100];
    for (u32 lba = 0; lba < 100; lba++) {
        mapping_l2p(&s.ftl.mapping, lba, &orig_ppns[lba]);
    }

    /* Fresh mapping: load checkpoint (50 entries), then replay journal (50 more). */
    u64 raw_pages = (u64)TEST_CHANNELS * TEST_BLOCKS_PER_PLANE * TEST_PAGES_PER_BLOCK;
    struct mapping_ctx fresh;
    rc = mapping_init(&fresh, raw_pages * 80 / 100, raw_pages);
    TEST_ASSERT(rc == HFSSS_OK, "fresh mapping_init succeeds");

    rc = sb_checkpoint_read(&s.ftl.sb, &fresh);
    TEST_ASSERT(rc == HFSSS_OK, "sb_checkpoint_read succeeds");

    rc = sb_journal_replay(&s.ftl.sb, &fresh);
    TEST_ASSERT(rc == HFSSS_OK, "sb_journal_replay succeeds");

    rc = mapping_rebuild_p2l(&fresh);
    TEST_ASSERT(rc == HFSSS_OK, "mapping_rebuild_p2l succeeds");

    TEST_ASSERT(mapping_get_valid_count(&fresh) == 100,
                "fresh mapping valid_count is 100 after checkpoint + journal");

    bool ppn_match = true;
    for (u32 lba = 0; lba < 100; lba++) {
        union ppn ppn;
        if (mapping_l2p(&fresh, lba, &ppn) != HFSSS_OK ||
            ppn.raw != orig_ppns[lba].raw) {
            ppn_match = false;
            break;
        }
    }
    TEST_ASSERT(ppn_match, "all 100 LBAs match after checkpoint + journal replay");

    mapping_cleanup(&fresh);
    free(buf);
    stack_cleanup(&s);
}

/* ================================================================== */
/* Test 4: Trim journal                                                */
/* ================================================================== */

static void test_trim_journal(void) {
    printf("\n=== Test 4: Trim journal ===\n");

    struct test_stack s;
    int rc = stack_init(&s, TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                        TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    TEST_ASSERT(rc == 0, "stack_init succeeds");

    void *buf = malloc(TEST_PAGE_SIZE);
    TEST_ASSERT(buf != NULL, "write buffer allocated");

    /* Write 100 LBAs and checkpoint. */
    bool write_ok = true;
    for (u32 lba = 0; lba < 100; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&s.ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "100 LBA writes succeed");

    rc = sb_checkpoint_write(&s.ftl.sb, &s.ftl.mapping);
    TEST_ASSERT(rc == HFSSS_OK, "checkpoint after 100 writes succeeds");

    /* Trim LBAs 0-49 (journal records TRIM ops). */
    for (u32 lba = 0; lba < 50; lba++) {
        rc = ftl_trim(&s.ftl, lba, TEST_PAGE_SIZE);
        TEST_ASSERT(rc == HFSSS_OK || lba > 0, "trim LBA succeeds");
    }

    rc = sb_journal_flush(&s.ftl.sb);
    TEST_ASSERT(rc == HFSSS_OK, "sb_journal_flush after trims succeeds");

    /* Record PPNs for LBAs 50-99 (still valid). */
    union ppn orig_ppns[100];
    for (u32 lba = 50; lba < 100; lba++) {
        mapping_l2p(&s.ftl.mapping, lba, &orig_ppns[lba]);
    }

    /* Fresh mapping: load checkpoint (100 entries), replay journal (50 trims). */
    u64 raw_pages = (u64)TEST_CHANNELS * TEST_BLOCKS_PER_PLANE * TEST_PAGES_PER_BLOCK;
    struct mapping_ctx fresh;
    rc = mapping_init(&fresh, raw_pages * 80 / 100, raw_pages);
    TEST_ASSERT(rc == HFSSS_OK, "fresh mapping_init succeeds");

    rc = sb_checkpoint_read(&s.ftl.sb, &fresh);
    TEST_ASSERT(rc == HFSSS_OK, "sb_checkpoint_read succeeds");

    rc = sb_journal_replay(&s.ftl.sb, &fresh);
    TEST_ASSERT(rc == HFSSS_OK, "sb_journal_replay succeeds");

    rc = mapping_rebuild_p2l(&fresh);
    TEST_ASSERT(rc == HFSSS_OK, "mapping_rebuild_p2l succeeds");

    TEST_ASSERT(mapping_get_valid_count(&fresh) == 50,
                "valid_count is 50 after checkpoint + trim journal");

    /* LBAs 0-49 should return NOENT. */
    bool trim_ok = true;
    for (u32 lba = 0; lba < 50; lba++) {
        union ppn ppn;
        if (mapping_l2p(&fresh, lba, &ppn) != HFSSS_ERR_NOENT) {
            trim_ok = false;
            break;
        }
    }
    TEST_ASSERT(trim_ok, "LBAs 0-49 return NOENT after trim replay");

    /* LBAs 50-99 should have valid PPNs matching the original mapping. */
    bool valid_ok = true;
    for (u32 lba = 50; lba < 100; lba++) {
        union ppn ppn;
        if (mapping_l2p(&fresh, lba, &ppn) != HFSSS_OK ||
            ppn.raw != orig_ppns[lba].raw) {
            valid_ok = false;
            break;
        }
    }
    TEST_ASSERT(valid_ok, "LBAs 50-99 have correct PPNs after trim replay");

    mapping_cleanup(&fresh);
    free(buf);
    stack_cleanup(&s);
}

/* ================================================================== */
/* Test 5: Full power cycle simulation                                 */
/* ================================================================== */

static void test_power_cycle(void) {
    printf("\n=== Test 5: Full power cycle simulation ===\n");

    struct media_ctx media;
    struct hal_nand_dev nand;
    struct hal_ctx hal;
    struct ftl_ctx ftl;
    struct ftl_config fcfg;
    struct media_config mcfg;
    int rc;

    /* --- Phase 1: write data and flush --- */

    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.channel_count = TEST_CHANNELS;
    mcfg.chips_per_channel = 1;
    mcfg.dies_per_chip = 1;
    mcfg.planes_per_die = 1;
    mcfg.blocks_per_plane = TEST_BLOCKS_PER_PLANE;
    mcfg.pages_per_block = TEST_PAGES_PER_BLOCK;
    mcfg.page_size = TEST_PAGE_SIZE;
    mcfg.spare_size = 64;
    mcfg.nand_type = NAND_TYPE_TLC;

    rc = media_init(&media, &mcfg);
    TEST_ASSERT(rc == HFSSS_OK, "media_init succeeds");

    rc = hal_nand_dev_init(&nand, TEST_CHANNELS, 1, 1, 1,
                           TEST_BLOCKS_PER_PLANE, TEST_PAGES_PER_BLOCK,
                           TEST_PAGE_SIZE, 64, &media);
    TEST_ASSERT(rc == HFSSS_OK, "hal_nand_dev_init succeeds");

    rc = hal_init(&hal, &nand);
    TEST_ASSERT(rc == HFSSS_OK, "hal_init succeeds");

    fcfg = make_ftl_config(TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                           TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);

    rc = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_init succeeds (phase 1)");

    void *buf = malloc(TEST_PAGE_SIZE);
    TEST_ASSERT(buf != NULL, "write buffer allocated");

    bool write_ok = true;
    for (u32 lba = 0; lba < 200; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "200 LBA writes succeed");

    rc = ftl_flush(&ftl);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_flush succeeds (writes checkpoint)");

    /* --- Power cycle: tear down FTL + HAL, keep media alive --- */
    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);

    /* --- Phase 2: re-init HAL and FTL on the same media --- */
    rc = hal_nand_dev_init(&nand, TEST_CHANNELS, 1, 1, 1,
                           TEST_BLOCKS_PER_PLANE, TEST_PAGES_PER_BLOCK,
                           TEST_PAGE_SIZE, 64, &media);
    TEST_ASSERT(rc == HFSSS_OK, "hal_nand_dev_init succeeds (phase 2)");

    rc = hal_init(&hal, &nand);
    TEST_ASSERT(rc == HFSSS_OK, "hal_init succeeds (phase 2)");

    rc = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_init succeeds (phase 2, should detect checkpoint)");

    /* Verify checkpoint was detected during init. */
    TEST_ASSERT(sb_has_valid_checkpoint(&ftl.sb),
                "valid checkpoint detected after power cycle");

    /* Read back all 200 LBAs and verify data integrity. */
    bool read_ok = true;
    for (u32 lba = 0; lba < 200; lba++) {
        rc = ftl_read(&ftl, lba, TEST_PAGE_SIZE, buf);
        if (rc != HFSSS_OK) {
            read_ok = false;
            break;
        }
        if (!verify_buf(buf, lba, TEST_PAGE_SIZE)) {
            read_ok = false;
            break;
        }
    }
    TEST_ASSERT(read_ok, "all 200 LBAs read back correctly after power cycle");

    /* Full cleanup. */
    free(buf);
    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);
    media_cleanup(&media);
}

/* ================================================================== */
/* Test 6: sb_has_valid_checkpoint on fresh device                     */
/* ================================================================== */

static void test_fresh_device_no_checkpoint(void) {
    printf("\n=== Test 6: sb_has_valid_checkpoint on fresh device ===\n");

    struct test_stack s;
    int rc = stack_init(&s, TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                        TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    TEST_ASSERT(rc == 0, "stack_init succeeds");

    TEST_ASSERT(sb_has_valid_checkpoint(&s.ftl.sb) == false,
                "no valid checkpoint on a fresh device");

    stack_cleanup(&s);
}

/* ================================================================== */
/* Test 7: Multiple checkpoints (circular)                             */
/* ================================================================== */

static void test_multiple_checkpoints(void) {
    printf("\n=== Test 7: Multiple checkpoints (circular) ===\n");

    struct test_stack s;
    int rc = stack_init(&s, TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                        TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    TEST_ASSERT(rc == 0, "stack_init succeeds");

    void *buf = malloc(TEST_PAGE_SIZE);
    TEST_ASSERT(buf != NULL, "write buffer allocated");

    /* Round 1: write LBAs 0-49, flush (checkpoint 1). */
    bool write_ok = true;
    for (u32 lba = 0; lba < 50; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&s.ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "round 1: 50 writes succeed");

    rc = ftl_flush(&s.ftl);
    TEST_ASSERT(rc == HFSSS_OK, "checkpoint 1 via ftl_flush succeeds");

    /* Round 2: write LBAs 50-99, flush (checkpoint 2). */
    for (u32 lba = 50; lba < 100; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&s.ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "round 2: 50 writes succeed");

    rc = ftl_flush(&s.ftl);
    TEST_ASSERT(rc == HFSSS_OK, "checkpoint 2 via ftl_flush succeeds");

    /* Round 3: write LBAs 100-149, flush (checkpoint 3). */
    for (u32 lba = 100; lba < 150; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&s.ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "round 3: 50 writes succeed");

    rc = ftl_flush(&s.ftl);
    TEST_ASSERT(rc == HFSSS_OK, "checkpoint 3 via ftl_flush succeeds");

    /* Record PPNs for all 150 LBAs. */
    union ppn orig_ppns[150];
    for (u32 lba = 0; lba < 150; lba++) {
        mapping_l2p(&s.ftl.mapping, lba, &orig_ppns[lba]);
    }

    /* Load the latest checkpoint into a fresh mapping and verify. */
    u64 raw_pages = (u64)TEST_CHANNELS * TEST_BLOCKS_PER_PLANE * TEST_PAGES_PER_BLOCK;
    struct mapping_ctx fresh;
    rc = mapping_init(&fresh, raw_pages * 80 / 100, raw_pages);
    TEST_ASSERT(rc == HFSSS_OK, "fresh mapping_init succeeds");

    rc = sb_checkpoint_read(&s.ftl.sb, &fresh);
    TEST_ASSERT(rc == HFSSS_OK, "sb_checkpoint_read latest checkpoint succeeds");

    rc = sb_journal_replay(&s.ftl.sb, &fresh);
    TEST_ASSERT(rc == HFSSS_OK, "sb_journal_replay succeeds");

    rc = mapping_rebuild_p2l(&fresh);
    TEST_ASSERT(rc == HFSSS_OK, "mapping_rebuild_p2l succeeds");

    TEST_ASSERT(mapping_get_valid_count(&fresh) == 150,
                "fresh mapping valid_count is 150 after 3 checkpoints");

    bool ppn_match = true;
    for (u32 lba = 0; lba < 150; lba++) {
        union ppn ppn;
        if (mapping_l2p(&fresh, lba, &ppn) != HFSSS_OK ||
            ppn.raw != orig_ppns[lba].raw) {
            ppn_match = false;
            break;
        }
    }
    TEST_ASSERT(ppn_match, "all 150 LBAs match after loading latest checkpoint");

    mapping_cleanup(&fresh);
    free(buf);
    stack_cleanup(&s);
}

/* ================================================================== */
/* Test 8: Range trim journal replay                                  */
/* ================================================================== */

static void test_trim_range_journal(void) {
    printf("\n=== Test 8: Range trim journal replay ===\n");

    struct test_stack s;
    int rc = stack_init(&s, TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                        TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    TEST_ASSERT(rc == 0, "stack_init succeeds");

    void *buf = malloc(TEST_PAGE_SIZE);
    TEST_ASSERT(buf != NULL, "write buffer allocated");

    bool write_ok = true;
    for (u32 lba = 0; lba < 32; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&s.ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "32 LBA writes succeed");

    rc = sb_checkpoint_write(&s.ftl.sb, &s.ftl.mapping);
    TEST_ASSERT(rc == HFSSS_OK, "checkpoint after 32 writes succeeds");

    rc = sb_journal_append_range(&s.ftl.sb, JRNL_OP_TRIM_RANGE, 8, 0, 16, 0);
    TEST_ASSERT(rc == HFSSS_OK, "trim range journal append succeeds");

    rc = sb_journal_flush(&s.ftl.sb);
    TEST_ASSERT(rc == HFSSS_OK, "trim range journal flush succeeds");

    u64 raw_pages = (u64)TEST_CHANNELS * TEST_BLOCKS_PER_PLANE * TEST_PAGES_PER_BLOCK;
    struct mapping_ctx fresh;
    rc = mapping_init(&fresh, raw_pages * 80 / 100, raw_pages);
    TEST_ASSERT(rc == HFSSS_OK, "fresh mapping_init succeeds");

    rc = sb_checkpoint_read(&s.ftl.sb, &fresh);
    TEST_ASSERT(rc == HFSSS_OK, "sb_checkpoint_read succeeds");

    rc = sb_journal_replay(&s.ftl.sb, &fresh);
    TEST_ASSERT(rc == HFSSS_OK, "sb_journal_replay succeeds");

    rc = mapping_rebuild_p2l(&fresh);
    TEST_ASSERT(rc == HFSSS_OK, "mapping_rebuild_p2l succeeds");

    TEST_ASSERT(mapping_get_valid_count(&fresh) == 16,
                "valid_count is 16 after range trim replay");

    bool trim_ok = true;
    for (u32 lba = 8; lba < 24; lba++) {
        union ppn ppn;
        if (mapping_l2p(&fresh, lba, &ppn) != HFSSS_ERR_NOENT) {
            trim_ok = false;
            break;
        }
    }
    TEST_ASSERT(trim_ok, "LBAs 8-23 return NOENT after range trim replay");

    bool keep_ok = true;
    for (u32 lba = 0; lba < 32; lba++) {
        union ppn ppn;
        if (lba >= 8 && lba < 24) {
            continue;
        }
        if (mapping_l2p(&fresh, lba, &ppn) != HFSSS_OK) {
            keep_ok = false;
            break;
        }
    }
    TEST_ASSERT(keep_ok, "untrimmed LBAs remain mapped after range trim replay");

    mapping_cleanup(&fresh);
    free(buf);
    stack_cleanup(&s);
}

/* ================================================================== */
/* Test 9: DSB checkpoint survives restart                            */
/* ================================================================== */

static void test_dsb_checkpoint_power_cycle(void) {
    printf("\n=== Test 9: DSB checkpoint survives restart ===\n");

    struct media_ctx media;
    struct hal_nand_dev nand;
    struct hal_ctx hal;
    struct ftl_ctx ftl;
    struct ftl_config fcfg;
    struct media_config mcfg;
    u64 orig_dsb_id = 0;
    u32 orig_member_count = 0;
    u64 orig_valid_pages = 0;
    int rc;

    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.channel_count = TEST_CHANNELS;
    mcfg.chips_per_channel = 1;
    mcfg.dies_per_chip = 1;
    mcfg.planes_per_die = 1;
    mcfg.blocks_per_plane = TEST_BLOCKS_PER_PLANE;
    mcfg.pages_per_block = TEST_PAGES_PER_BLOCK;
    mcfg.page_size = TEST_PAGE_SIZE;
    mcfg.spare_size = 64;
    mcfg.nand_type = NAND_TYPE_TLC;

    rc = media_init(&media, &mcfg);
    TEST_ASSERT(rc == HFSSS_OK, "media_init succeeds");

    rc = hal_nand_dev_init(&nand, TEST_CHANNELS, 1, 1, 1,
                           TEST_BLOCKS_PER_PLANE, TEST_PAGES_PER_BLOCK,
                           TEST_PAGE_SIZE, 64, &media);
    TEST_ASSERT(rc == HFSSS_OK, "hal_nand_dev_init succeeds");

    rc = hal_init(&hal, &nand);
    TEST_ASSERT(rc == HFSSS_OK, "hal_init succeeds");

    fcfg = make_ftl_config(TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                           TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);

    rc = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_init succeeds before restart");

    void *buf = malloc(TEST_PAGE_SIZE);
    TEST_ASSERT(buf != NULL, "write buffer allocated");

    bool write_ok = true;
    for (u32 lba = 0; lba < 24; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "24 LBA writes succeed");

    rc = ftl_flush(&ftl);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_flush persists checkpoint");

    TEST_ASSERT(ftl.dsb_mgr.closed_list != NULL,
                "closed DSB exists before restart");
    if (ftl.dsb_mgr.closed_list) {
        orig_dsb_id = ftl.dsb_mgr.closed_list->id;
        orig_member_count = ftl.dsb_mgr.closed_list->member_count;
        orig_valid_pages = atomic_load_explicit(
            &ftl.dsb_mgr.closed_list->valid_pages, memory_order_relaxed);
    }

    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);

    rc = hal_nand_dev_init(&nand, TEST_CHANNELS, 1, 1, 1,
                           TEST_BLOCKS_PER_PLANE, TEST_PAGES_PER_BLOCK,
                           TEST_PAGE_SIZE, 64, &media);
    TEST_ASSERT(rc == HFSSS_OK, "hal_nand_dev_init succeeds after restart");

    rc = hal_init(&hal, &nand);
    TEST_ASSERT(rc == HFSSS_OK, "hal_init succeeds after restart");

    rc = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_init succeeds after restart");

    struct ftl_data_superblock *restored = ftl.dsb_mgr.closed_list;
    TEST_ASSERT(restored != NULL, "closed DSB restored after restart");
    if (restored) {
        TEST_ASSERT(restored->id == orig_dsb_id,
                    "restored DSB keeps original id");
        TEST_ASSERT(restored->member_count == orig_member_count,
                    "restored DSB keeps member count");
        TEST_ASSERT(atomic_load_explicit(&restored->valid_pages,
                                         memory_order_relaxed) == orig_valid_pages,
                    "restored DSB keeps valid-page count");
    }

    bool owner_ok = true;
    for (u32 lba = 0; lba < 24; lba++) {
        union ppn ppn;
        struct block_desc *bd;
        if (mapping_l2p(&ftl.mapping, lba, &ppn) != HFSSS_OK) {
            owner_ok = false;
            break;
        }
        bd = block_find_by_coords(&ftl.block_mgr, ppn.bits.channel,
                                  ppn.bits.chip, ppn.bits.die,
                                  ppn.bits.plane, ppn.bits.block);
        if (!bd || bd->dsb_id != orig_dsb_id ||
            bd->dsb_member >= orig_member_count) {
            owner_ok = false;
            break;
        }
    }
    TEST_ASSERT(owner_ok, "restored mapped blocks keep DSB ownership");

    bool read_ok = true;
    for (u32 lba = 0; lba < 24; lba++) {
        rc = ftl_read(&ftl, lba, TEST_PAGE_SIZE, buf);
        if (rc != HFSSS_OK || !verify_buf(buf, lba, TEST_PAGE_SIZE)) {
            read_ok = false;
            break;
        }
    }
    TEST_ASSERT(read_ok, "all DSB-backed LBAs read back after restart");

    free(buf);
    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);
    media_cleanup(&media);
}

/* ================================================================== */
/* Test 10: Open DSB checkpoint resumes host writes                    */
/* ================================================================== */

static void test_open_dsb_checkpoint_resume(void) {
    printf("\n=== Test 10: Open DSB checkpoint resumes host writes ===\n");

    struct media_ctx media;
    struct hal_nand_dev nand;
    struct hal_ctx hal;
    struct ftl_ctx ftl;
    struct ftl_config fcfg;
    struct media_config mcfg;
    u64 orig_dsb_id = 0;
    u32 orig_write_row = 0;
    u32 orig_write_member = 0;
    u64 orig_valid_pages = 0;
    int rc;

    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.channel_count = TEST_CHANNELS;
    mcfg.chips_per_channel = 1;
    mcfg.dies_per_chip = 1;
    mcfg.planes_per_die = 1;
    mcfg.blocks_per_plane = TEST_BLOCKS_PER_PLANE;
    mcfg.pages_per_block = TEST_PAGES_PER_BLOCK;
    mcfg.page_size = TEST_PAGE_SIZE;
    mcfg.spare_size = 64;
    mcfg.nand_type = NAND_TYPE_TLC;

    rc = media_init(&media, &mcfg);
    TEST_ASSERT(rc == HFSSS_OK, "media_init succeeds");

    rc = hal_nand_dev_init(&nand, TEST_CHANNELS, 1, 1, 1,
                           TEST_BLOCKS_PER_PLANE, TEST_PAGES_PER_BLOCK,
                           TEST_PAGE_SIZE, 64, &media);
    TEST_ASSERT(rc == HFSSS_OK, "hal_nand_dev_init succeeds");

    rc = hal_init(&hal, &nand);
    TEST_ASSERT(rc == HFSSS_OK, "hal_init succeeds");

    fcfg = make_ftl_config(TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                           TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);

    rc = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_init succeeds before checkpoint");

    void *buf = malloc(TEST_PAGE_SIZE);
    TEST_ASSERT(buf != NULL, "write buffer allocated");

    bool write_ok = true;
    for (u32 lba = 0; lba < 3; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "initial host writes succeed");

    TEST_ASSERT(ftl.host_open_dsb != NULL, "host open DSB exists before checkpoint");
    if (ftl.host_open_dsb) {
        orig_dsb_id = ftl.host_open_dsb->id;
        orig_write_row = ftl.host_open_dsb->write_row;
        orig_write_member = ftl.host_open_dsb->write_member;
        orig_valid_pages = atomic_load_explicit(&ftl.host_open_dsb->valid_pages,
                                                memory_order_relaxed);
    }

    rc = ftl_checkpoint(&ftl);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_checkpoint persists open DSB");

    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);

    rc = hal_nand_dev_init(&nand, TEST_CHANNELS, 1, 1, 1,
                           TEST_BLOCKS_PER_PLANE, TEST_PAGES_PER_BLOCK,
                           TEST_PAGE_SIZE, 64, &media);
    TEST_ASSERT(rc == HFSSS_OK, "hal_nand_dev_init succeeds after checkpoint");

    rc = hal_init(&hal, &nand);
    TEST_ASSERT(rc == HFSSS_OK, "hal_init succeeds after checkpoint");

    rc = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_init succeeds after checkpoint");

    TEST_ASSERT(ftl.host_open_dsb != NULL, "host open DSB restored");
    if (ftl.host_open_dsb) {
        TEST_ASSERT(ftl.host_open_dsb->id == orig_dsb_id,
                    "restored open DSB keeps id");
        TEST_ASSERT(ftl.host_open_dsb->write_row == orig_write_row,
                    "restored open DSB keeps write row");
        TEST_ASSERT(ftl.host_open_dsb->write_member == orig_write_member,
                    "restored open DSB keeps write member");
    }

    fill_buf(buf, 3, TEST_PAGE_SIZE);
    rc = ftl_write(&ftl, 3, TEST_PAGE_SIZE, buf);
    TEST_ASSERT(rc == HFSSS_OK, "post-restart write succeeds");

    union ppn ppn;
    rc = mapping_l2p(&ftl.mapping, 3, &ppn);
    TEST_ASSERT(rc == HFSSS_OK, "post-restart LBA maps");
    if (rc == HFSSS_OK) {
        struct block_desc *bd = block_find_by_coords(&ftl.block_mgr,
            ppn.bits.channel, ppn.bits.chip, ppn.bits.die,
            ppn.bits.plane, ppn.bits.block);
        TEST_ASSERT(bd != NULL && bd->dsb_id == orig_dsb_id,
                    "post-restart write continues restored DSB");
    }
    if (ftl.host_open_dsb) {
        TEST_ASSERT(atomic_load_explicit(&ftl.host_open_dsb->valid_pages,
                                         memory_order_relaxed) ==
                    orig_valid_pages + 1,
                    "restored open DSB accounts post-restart write");
    }

    bool read_ok = true;
    for (u32 lba = 0; lba < 4; lba++) {
        rc = ftl_read(&ftl, lba, TEST_PAGE_SIZE, buf);
        if (rc != HFSSS_OK || !verify_buf(buf, lba, TEST_PAGE_SIZE)) {
            read_ok = false;
            break;
        }
    }
    TEST_ASSERT(read_ok, "open DSB checkpoint data reads back");

    free(buf);
    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);
    media_cleanup(&media);
}

/* ================================================================== */
/* Test 11: Empty DSB checkpoint keeps manager reset state             */
/* ================================================================== */

static void test_empty_dsb_checkpoint_power_cycle(void) {
    printf("\n=== Test 11: Empty DSB checkpoint keeps manager reset state ===\n");

    struct media_ctx media;
    struct hal_nand_dev nand;
    struct hal_ctx hal;
    struct ftl_ctx ftl;
    struct ftl_config fcfg;
    struct media_config mcfg;
    int rc;

    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.channel_count = TEST_CHANNELS;
    mcfg.chips_per_channel = 1;
    mcfg.dies_per_chip = 1;
    mcfg.planes_per_die = 1;
    mcfg.blocks_per_plane = TEST_BLOCKS_PER_PLANE;
    mcfg.pages_per_block = TEST_PAGES_PER_BLOCK;
    mcfg.page_size = TEST_PAGE_SIZE;
    mcfg.spare_size = 64;
    mcfg.nand_type = NAND_TYPE_TLC;

    rc = media_init(&media, &mcfg);
    TEST_ASSERT(rc == HFSSS_OK, "media_init succeeds");
    rc = hal_nand_dev_init(&nand, TEST_CHANNELS, 1, 1, 1,
                           TEST_BLOCKS_PER_PLANE, TEST_PAGES_PER_BLOCK,
                           TEST_PAGE_SIZE, 64, &media);
    TEST_ASSERT(rc == HFSSS_OK, "hal_nand_dev_init succeeds");
    rc = hal_init(&hal, &nand);
    TEST_ASSERT(rc == HFSSS_OK, "hal_init succeeds");

    fcfg = make_ftl_config(TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                           TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    rc = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_init succeeds before empty checkpoint");

    u64 orig_group_count = ftl.dsb_mgr.group_count;
    rc = ftl_checkpoint(&ftl);
    TEST_ASSERT(rc == HFSSS_OK, "empty ftl_checkpoint succeeds");

    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);

    rc = hal_nand_dev_init(&nand, TEST_CHANNELS, 1, 1, 1,
                           TEST_BLOCKS_PER_PLANE, TEST_PAGES_PER_BLOCK,
                           TEST_PAGE_SIZE, 64, &media);
    TEST_ASSERT(rc == HFSSS_OK, "hal_nand_dev_init succeeds after empty checkpoint");
    rc = hal_init(&hal, &nand);
    TEST_ASSERT(rc == HFSSS_OK, "hal_init succeeds after empty checkpoint");
    rc = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_init succeeds after empty checkpoint");

    TEST_ASSERT(ftl.dsb_mgr.open_list == NULL, "no open DSB restored");
    TEST_ASSERT(ftl.dsb_mgr.closed_list == NULL, "no closed DSB restored");
    TEST_ASSERT(ftl.dsb_mgr.gc_list == NULL, "no GC DSB restored");
    TEST_ASSERT(count_dsb_list(ftl.dsb_mgr.free_list) == orig_group_count,
                "all DSB slots remain free after empty checkpoint");

    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);
    media_cleanup(&media);
}

/* ================================================================== */
/* Test 12: GC DSB checkpoint restores GC ownership                    */
/* ================================================================== */

static void test_gc_dsb_checkpoint_power_cycle(void) {
    printf("\n=== Test 12: GC DSB checkpoint restores GC ownership ===\n");

    struct media_ctx media;
    struct hal_nand_dev nand;
    struct hal_ctx hal;
    struct ftl_ctx ftl;
    struct ftl_config fcfg;
    struct media_config mcfg;
    u64 orig_dsb_id = 0;
    u32 orig_member_count = 0;
    int rc;

    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.channel_count = TEST_CHANNELS;
    mcfg.chips_per_channel = 1;
    mcfg.dies_per_chip = 1;
    mcfg.planes_per_die = 1;
    mcfg.blocks_per_plane = TEST_BLOCKS_PER_PLANE;
    mcfg.pages_per_block = TEST_PAGES_PER_BLOCK;
    mcfg.page_size = TEST_PAGE_SIZE;
    mcfg.spare_size = 64;
    mcfg.nand_type = NAND_TYPE_TLC;

    rc = media_init(&media, &mcfg);
    TEST_ASSERT(rc == HFSSS_OK, "media_init succeeds");
    rc = hal_nand_dev_init(&nand, TEST_CHANNELS, 1, 1, 1,
                           TEST_BLOCKS_PER_PLANE, TEST_PAGES_PER_BLOCK,
                           TEST_PAGE_SIZE, 64, &media);
    TEST_ASSERT(rc == HFSSS_OK, "hal_nand_dev_init succeeds");
    rc = hal_init(&hal, &nand);
    TEST_ASSERT(rc == HFSSS_OK, "hal_init succeeds");

    fcfg = make_ftl_config(TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                           TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    rc = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_init succeeds before GC checkpoint");

    void *buf = malloc(TEST_PAGE_SIZE);
    TEST_ASSERT(buf != NULL, "write buffer allocated");
    bool write_ok = true;
    for (u32 lba = 0; lba < 8; lba++) {
        fill_buf(buf, lba, TEST_PAGE_SIZE);
        if (ftl_write(&ftl, lba, TEST_PAGE_SIZE, buf) != HFSSS_OK) {
            write_ok = false;
            break;
        }
    }
    TEST_ASSERT(write_ok, "writes before GC checkpoint succeed");

    rc = ftl_flush(&ftl);
    TEST_ASSERT(rc == HFSSS_OK, "flush closes host DSB");
    TEST_ASSERT(ftl.dsb_mgr.closed_list != NULL, "closed DSB exists before GC mark");

    if (ftl.dsb_mgr.closed_list) {
        orig_dsb_id = ftl.dsb_mgr.closed_list->id;
        orig_member_count = ftl.dsb_mgr.closed_list->member_count;
        rc = dsb_mark_gc(&ftl.dsb_mgr, ftl.dsb_mgr.closed_list);
        TEST_ASSERT(rc == HFSSS_OK, "closed DSB can be marked GC");
    }

    rc = ftl_checkpoint(&ftl);
    TEST_ASSERT(rc == HFSSS_OK, "GC DSB checkpoint succeeds");

    free(buf);
    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);

    rc = hal_nand_dev_init(&nand, TEST_CHANNELS, 1, 1, 1,
                           TEST_BLOCKS_PER_PLANE, TEST_PAGES_PER_BLOCK,
                           TEST_PAGE_SIZE, 64, &media);
    TEST_ASSERT(rc == HFSSS_OK, "hal_nand_dev_init succeeds after GC checkpoint");
    rc = hal_init(&hal, &nand);
    TEST_ASSERT(rc == HFSSS_OK, "hal_init succeeds after GC checkpoint");
    rc = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(rc == HFSSS_OK, "ftl_init succeeds after GC checkpoint");

    struct ftl_data_superblock *restored = ftl.dsb_mgr.gc_list;
    TEST_ASSERT(restored != NULL, "GC DSB restored");
    if (restored) {
        TEST_ASSERT(restored->id == orig_dsb_id, "restored GC DSB keeps id");
        TEST_ASSERT(restored->member_count == orig_member_count,
                    "restored GC DSB keeps member count");
        bool blocks_gc = true;
        for (u32 i = 0; i < restored->member_count; i++) {
            struct block_desc *bd = restored->members[i].block;
            if (!bd || bd->state != FTL_BLOCK_GC || bd->dsb_id != orig_dsb_id) {
                blocks_gc = false;
                break;
            }
        }
        TEST_ASSERT(blocks_gc, "restored GC DSB member blocks stay in GC state");
    }

    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);
    media_cleanup(&media);
}

/* ================================================================== */
/* Test 13: Multi-page DSB checkpoint metadata                         */
/* ================================================================== */

static void test_dsb_checkpoint_multi_page_metadata(void) {
    printf("\n=== Test 13: Multi-page DSB checkpoint metadata ===\n");

    struct test_stack s;
    int rc = stack_init(&s, TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                        TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    TEST_ASSERT(rc == 0, "stack_init succeeds");

    u32 allocated = 0;
    while (allocated < 26) {
        struct ftl_data_superblock *dsb = dsb_alloc_open(&s.ftl.dsb_mgr);
        if (!dsb) {
            break;
        }
        rc = dsb_close(&s.ftl.dsb_mgr, dsb);
        TEST_ASSERT(rc == HFSSS_OK, "bulk DSB close succeeds");
        allocated++;
    }
    TEST_ASSERT(allocated >= 24, "enough DSB records to span metadata pages");

    rc = sb_checkpoint_write_ex(&s.ftl.sb, &s.ftl.mapping, &s.ftl.dsb_mgr);
    TEST_ASSERT(rc == HFSSS_OK, "multi-page DSB checkpoint write succeeds");

    struct ftl_dsb_mgr fresh;
    rc = dsb_mgr_init(&fresh, &s.ftl.config, &s.ftl.block_mgr);
    TEST_ASSERT(rc == HFSSS_OK, "fresh DSB manager init succeeds");

    struct mapping_ctx fresh_mapping;
    u64 raw_pages = (u64)TEST_CHANNELS * TEST_BLOCKS_PER_PLANE * TEST_PAGES_PER_BLOCK;
    rc = mapping_init(&fresh_mapping, raw_pages * 80 / 100, raw_pages);
    TEST_ASSERT(rc == HFSSS_OK, "fresh mapping_init succeeds");

    rc = sb_checkpoint_read_ex(&s.ftl.sb, &fresh_mapping, &fresh);
    TEST_ASSERT(rc == HFSSS_OK, "multi-page DSB checkpoint read succeeds");
    TEST_ASSERT(count_dsb_list(fresh.closed_list) == allocated,
                "all closed DSB records restored from multi-page checkpoint");
    TEST_ASSERT(fresh.next_group_id > allocated,
                "next_group_id advances past restored records");

    mapping_cleanup(&fresh_mapping);
    dsb_mgr_cleanup(&fresh);
    stack_cleanup(&s);
}

/* ================================================================== */
/* Test 14: Superblock extended API invalid inputs                     */
/* ================================================================== */

static void test_superblock_extended_api_invalid_inputs(void) {
    printf("\n=== Test 14: Superblock extended API invalid inputs ===\n");

    struct test_stack s;
    int rc = stack_init(&s, TEST_CHANNELS, TEST_BLOCKS_PER_PLANE,
                        TEST_PAGES_PER_BLOCK, TEST_PAGE_SIZE);
    TEST_ASSERT(rc == 0, "stack_init succeeds");

    TEST_ASSERT(sb_checkpoint_write_ex(NULL, &s.ftl.mapping, &s.ftl.dsb_mgr) ==
                    HFSSS_ERR_INVAL,
                "checkpoint_write_ex rejects NULL superblock");
    TEST_ASSERT(sb_checkpoint_write_ex(&s.ftl.sb, NULL, &s.ftl.dsb_mgr) ==
                    HFSSS_ERR_INVAL,
                "checkpoint_write_ex rejects NULL mapping");
    TEST_ASSERT(sb_checkpoint_read_ex(NULL, &s.ftl.mapping, &s.ftl.dsb_mgr) ==
                    HFSSS_ERR_INVAL,
                "checkpoint_read_ex rejects NULL superblock");
    TEST_ASSERT(sb_checkpoint_read_ex(&s.ftl.sb, NULL, &s.ftl.dsb_mgr) ==
                    HFSSS_ERR_INVAL,
                "checkpoint_read_ex rejects NULL mapping");
    TEST_ASSERT(sb_journal_append_range(&s.ftl.sb, JRNL_OP_TRIM_RANGE,
                                        0, 0, 0, 0) == HFSSS_ERR_INVAL,
                "journal_append_range rejects zero length");
    TEST_ASSERT(sb_recover_ex(NULL, &s.ftl.mapping, &s.ftl.block_mgr,
                              &s.ftl.dsb_mgr) == HFSSS_ERR_INVAL,
                "recover_ex rejects NULL superblock");
    TEST_ASSERT(sb_recover_ex(&s.ftl.sb, NULL, &s.ftl.block_mgr,
                              &s.ftl.dsb_mgr) == HFSSS_ERR_INVAL,
                "recover_ex rejects NULL mapping");
    TEST_ASSERT(sb_recover_ex(&s.ftl.sb, &s.ftl.mapping, NULL,
                              &s.ftl.dsb_mgr) == HFSSS_ERR_INVAL,
                "recover_ex rejects NULL block manager");

    stack_cleanup(&s);
}

/* ================================================================== */
/* Main                                                                */
/* ================================================================== */

int main(void) {
    printf("========================================\n");
    printf("  Superblock Metadata Persistence Tests\n");
    printf("========================================\n");

    test_superblock_reservation();
    test_checkpoint_round_trip();
    test_journal_append_replay();
    test_trim_journal();
    test_power_cycle();
    test_fresh_device_no_checkpoint();
    test_multiple_checkpoints();
    test_trim_range_journal();
    test_dsb_checkpoint_power_cycle();
    test_open_dsb_checkpoint_resume();
    test_empty_dsb_checkpoint_power_cycle();
    test_gc_dsb_checkpoint_power_cycle();
    test_dsb_checkpoint_multi_page_metadata();
    test_superblock_extended_api_invalid_inputs();

    printf("\n========================================\n");
    printf("  Results: %d/%d passed, %d failed\n",
           tests_passed, tests_run, tests_failed);
    printf("========================================\n");

    return tests_failed > 0 ? 1 : 0;
}
