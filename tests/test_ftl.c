#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <assert.h>
#include "common/log.h"
#include "media/media.h"
#include "hal/hal.h"
#include "ftl/ftl.h"
#include "ftl/taa.h"
#include "ftl/ecc.h"
#include "ftl/error.h"
#include "ftl/wear_level.h"

#define TEST_PASS 0
#define TEST_FAIL 1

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

/* Mapping Tests */
static int test_mapping(void)
{
    printf("\n=== Mapping Tests ===\n");

    struct mapping_ctx ctx;
    union ppn ppn;
    u64 lba;
    int ret;

    ret = mapping_init(&ctx, 1024, 4096);
    TEST_ASSERT(ret == HFSSS_OK, "mapping_init should succeed");

    /* Test insert */
    ppn.raw = 0x12345678;
    ret = mapping_insert(&ctx, 100, ppn);
    TEST_ASSERT(ret == HFSSS_OK, "mapping_insert should succeed");

    /* Test L2P lookup */
    union ppn ppn_out;
    ret = mapping_l2p(&ctx, 100, &ppn_out);
    TEST_ASSERT(ret == HFSSS_OK, "mapping_l2p should succeed");
    TEST_ASSERT(ppn_out.raw == ppn.raw, "L2P should return correct PPN");

    /* Test P2L lookup */
    ret = mapping_p2l(&ctx, ppn, &lba);
    TEST_ASSERT(ret == HFSSS_OK, "mapping_p2l should succeed");
    TEST_ASSERT(lba == 100, "P2L should return correct LBA");

    /* Test valid count */
    TEST_ASSERT(mapping_get_valid_count(&ctx) == 1, "valid count should be 1");

    /* Test update */
    union ppn ppn_new, ppn_old;
    ppn_new.raw = 0xABCDEF01;
    ret = mapping_update(&ctx, 100, ppn_new, &ppn_old);
    TEST_ASSERT(ret == HFSSS_OK, "mapping_update should succeed");
    TEST_ASSERT(ppn_old.raw == ppn.raw, "old PPN should match");

    /* Verify update */
    ret = mapping_l2p(&ctx, 100, &ppn_out);
    TEST_ASSERT(ret == HFSSS_OK, "mapping_l2p after update should succeed");
    TEST_ASSERT(ppn_out.raw == ppn_new.raw, "L2P should return new PPN");

    /* Test remove */
    ret = mapping_remove(&ctx, 100);
    TEST_ASSERT(ret == HFSSS_OK, "mapping_remove should succeed");
    TEST_ASSERT(mapping_get_valid_count(&ctx) == 0, "valid count should be 0 after remove");

    /* Test L2P after remove should fail */
    ret = mapping_l2p(&ctx, 100, &ppn_out);
    TEST_ASSERT(ret == HFSSS_ERR_NOENT, "mapping_l2p after remove should fail");

    mapping_cleanup(&ctx);

    /* Test NULL handling */
    TEST_ASSERT(mapping_init(NULL, 1024, 4096) == HFSSS_ERR_INVAL,
                "mapping_init with NULL should fail");
    mapping_cleanup(NULL);

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* Block Manager Tests */
static int test_block_mgr(void)
{
    printf("\n=== Block Manager Tests ===\n");

    struct block_mgr mgr;
    struct block_desc *block;
    int ret;

    ret = block_mgr_init(&mgr, 1, 1, 1, 1, 10);
    TEST_ASSERT(ret == HFSSS_OK, "block_mgr_init should succeed");

    /* Test free count */
    TEST_ASSERT(block_get_free_count(&mgr) == 10, "initial free count should be 10");

    /* Test allocate */
    block = block_alloc(&mgr);
    TEST_ASSERT(block != NULL, "block_alloc should succeed");
    TEST_ASSERT(block->state == FTL_BLOCK_OPEN, "block should be open");
    TEST_ASSERT(block_get_free_count(&mgr) == 9, "free count should be 9");

    /* Test mark closed */
    ret = block_mark_closed(&mgr, block);
    TEST_ASSERT(ret == HFSSS_OK, "block_mark_closed should succeed");
    TEST_ASSERT(block->state == FTL_BLOCK_CLOSED, "block should be closed");

    /* Test find victim */
    block = block_find_victim(&mgr, GC_POLICY_GREEDY);
    TEST_ASSERT(block != NULL, "block_find_victim should find a block");

    /* Test free */
    ret = block_free(&mgr, block);
    TEST_ASSERT(ret == HFSSS_OK, "block_free should succeed");
    TEST_ASSERT(block_get_free_count(&mgr) == 10, "free count should be 10 again");

    block_mgr_cleanup(&mgr);

    /* Test NULL handling */
    TEST_ASSERT(block_mgr_init(NULL, 1, 1, 1, 1, 10) == HFSSS_ERR_INVAL,
                "block_mgr_init with NULL should fail");
    block_mgr_cleanup(NULL);

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/*
 * test_block_mark_bad_from_free — verify that block_mark_bad removes a block
 * from the free list and permanently marks it FTL_BLOCK_BAD.
 *
 * Steps:
 *   1. Init a 10-block manager.
 *   2. Alloc one block (moves it to open list, free_count = 9).
 *   3. Return that block to the free list via block_free (free_count = 10).
 *   4. Confirm the descriptor is FREE.
 *   5. Call block_mark_bad on that descriptor.
 *   6. Assert: state == FTL_BLOCK_BAD, free_count == 9.
 *   7. Assert: block_alloc never returns that descriptor again.
 */
static void test_block_mark_bad_from_free(void)
{
    printf("\n=== block_mark_bad removes block from free list ===\n");

    struct block_mgr mgr;
    int ret;

    ret = block_mgr_init(&mgr, 1, 1, 1, 1, 10);
    TEST_ASSERT(ret == HFSSS_OK, "block_mgr_init should succeed");

    /* Alloc and immediately return to free list. */
    struct block_desc *target = block_alloc(&mgr);
    TEST_ASSERT(target != NULL, "block_alloc must return a descriptor");
    if (!target) { block_mgr_cleanup(&mgr); return; }

    TEST_ASSERT(target->state == FTL_BLOCK_OPEN, "allocated block state should be OPEN");

    ret = block_free(&mgr, target);
    TEST_ASSERT(ret == HFSSS_OK, "block_free should succeed");
    TEST_ASSERT(target->state == FTL_BLOCK_FREE, "block state after free should be FREE");
    TEST_ASSERT(block_get_free_count(&mgr) == 10, "free count should be 10 after returning block");

    /* Now retire it permanently via block_mark_bad. */
    ret = block_mark_bad(&mgr, target);
    TEST_ASSERT(ret == HFSSS_OK, "block_mark_bad should succeed");
    TEST_ASSERT(target->state == FTL_BLOCK_BAD, "block state must be BAD after block_mark_bad");

    u64 free_after_bad = block_get_free_count(&mgr);
    TEST_ASSERT(free_after_bad == 9,
                "free count must decrease by 1 after block_mark_bad on free block");

    /*
     * Drain all remaining allocatable blocks.  The retired block must never
     * appear among them.
     */
    bool target_reallocated = false;
    for (int i = 0; i < 9; i++) {
        struct block_desc *b = block_alloc(&mgr);
        if (b == target) {
            target_reallocated = true;
        }
        /* Put each block back so subsequent allocs keep working. */
        if (b) {
            block_free(&mgr, b);
        }
    }
    TEST_ASSERT(!target_reallocated,
                "bad block must never be returned by block_alloc");

    /*
     * Calling block_mark_bad on an already-BAD block must be idempotent and
     * must not change the free count.
     */
    ret = block_mark_bad(&mgr, target);
    TEST_ASSERT(ret == HFSSS_OK, "second block_mark_bad on BAD block should be idempotent");
    TEST_ASSERT(block_get_free_count(&mgr) == 9,
                "free count must be unchanged after idempotent block_mark_bad");

    block_mgr_cleanup(&mgr);
}

static void test_block_state_transition_matrix(void)
{
    printf("\n=== Block Manager State Transition Matrix ===\n");

    struct block_mgr mgr;
    int ret = block_mgr_init(&mgr, 2, 2, 1, 2, 4);
    TEST_ASSERT(ret == HFSSS_OK, "block-matrix: block_mgr_init succeeds");
    if (ret != HFSSS_OK) {
        return;
    }

    TEST_ASSERT(block_alloc(NULL) == NULL, "block-matrix: alloc NULL rejected");
    TEST_ASSERT(block_alloc_for_channel_plane(NULL, 0, 0) == NULL,
                "block-matrix: alloc shard NULL rejected");

    struct block_desc *fallback = block_alloc_for_channel_plane(&mgr, 99, 0);
    TEST_ASSERT(fallback != NULL,
                "block-matrix: invalid shard falls back to global alloc");
    block_free(&mgr, fallback);

    struct block_desc *b0 = block_alloc_for_channel_plane(&mgr, 0, 0);
    struct block_desc *b1 = block_alloc_for_channel_plane(&mgr, 0, 1);
    struct block_desc *b2 = block_alloc_for_channel_plane(&mgr, 1, 0);
    TEST_ASSERT(b0 && b1 && b2, "block-matrix: allocated three blocks");

    TEST_ASSERT(block_get_valid_page_count(NULL) == 0,
                "block-matrix: valid count NULL is zero");
    TEST_ASSERT(block_get_invalid_page_count(NULL) == 0,
                "block-matrix: invalid count NULL is zero");
    TEST_ASSERT(block_free(NULL, b0) == HFSSS_ERR_INVAL,
                "block-matrix: block_free NULL mgr rejected");
    TEST_ASSERT(block_mark_closed(NULL, b0) == HFSSS_ERR_INVAL,
                "block-matrix: mark_closed NULL mgr rejected");
    TEST_ASSERT(block_mark_gc(NULL, b0) == HFSSS_ERR_INVAL,
                "block-matrix: mark_gc NULL mgr rejected");
    TEST_ASSERT(block_unmark_gc(NULL, b0) == HFSSS_ERR_INVAL,
                "block-matrix: unmark_gc NULL mgr rejected");
    TEST_ASSERT(block_mark_reserved(NULL, b0) == HFSSS_ERR_INVAL,
                "block-matrix: mark_reserved NULL mgr rejected");
    TEST_ASSERT(block_find_by_coords(NULL, 0, 0, 0, 0, 0) == NULL,
                "block-matrix: find_by_coords NULL mgr rejected");

    ret = block_mark_closed(&mgr, b0);
    TEST_ASSERT(ret == HFSSS_OK && b0->state == FTL_BLOCK_CLOSED,
                "block-matrix: open block closes");
    ret = block_mark_closed(&mgr, b0);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL,
                "block-matrix: closing already closed block rejected");

    b0->valid_page_count = 4;
    b0->invalid_page_count = 1;
    b0->erase_count = 2;
    b0->last_write_ts = 200;
    b1->last_write_ts = 100;
    block_mark_closed(&mgr, b1);
    b1->valid_page_count = 1;
    b1->invalid_page_count = 3;
    b1->erase_count = 0;

    TEST_ASSERT(block_find_victim(NULL, GC_POLICY_GREEDY) == NULL,
                "block-matrix: victim NULL mgr rejected");
    TEST_ASSERT(block_find_victim(&mgr, GC_POLICY_GREEDY) == b1,
                "block-matrix: greedy picks most invalid pages");
    TEST_ASSERT(block_find_victim(&mgr, GC_POLICY_COST_BENEFIT) == b1,
                "block-matrix: cost-benefit picks lowest score");
    TEST_ASSERT(block_find_victim(&mgr, GC_POLICY_FIFO) == b1,
                "block-matrix: FIFO picks oldest closed block");
    TEST_ASSERT(block_find_victim(&mgr, 999) != NULL,
                "block-matrix: unknown policy returns first closed block");

    ret = block_mark_gc(&mgr, b0);
    TEST_ASSERT(ret == HFSSS_OK && b0->state == FTL_BLOCK_GC,
                "block-matrix: closed block moves to GC");
    ret = block_mark_gc(&mgr, b0);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL,
                "block-matrix: marking GC block as GC rejected");
    ret = block_unmark_gc(&mgr, b0);
    TEST_ASSERT(ret == HFSSS_OK && b0->state == FTL_BLOCK_CLOSED,
                "block-matrix: GC block returns to closed list");
    ret = block_unmark_gc(&mgr, b0);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL,
                "block-matrix: unmark non-GC block rejected");

    struct block_desc *found = block_find_by_coords(
        &mgr, b2->channel, b2->chip, b2->die, b2->plane, b2->block_id);
    TEST_ASSERT(found == b2, "block-matrix: find_by_coords locates block");
    TEST_ASSERT(block_find_by_coords(&mgr, 99, 0, 0, 0, 0) == NULL,
                "block-matrix: out-of-range coords return NULL");

    u64 free_before = block_get_free_count(&mgr);
    ret = block_free(&mgr, b2);
    TEST_ASSERT(ret == HFSSS_OK && b2->state == FTL_BLOCK_FREE,
                "block-matrix: open block returns to free list");
    ret = block_mark_reserved(&mgr, b2);
    TEST_ASSERT(ret == HFSSS_OK && b2->state == FTL_BLOCK_RESERVED,
                "block-matrix: free block can be reserved");
    TEST_ASSERT(block_get_free_count(&mgr) == free_before,
                "block-matrix: reserve consumes one free block after prior free");
    ret = block_mark_reserved(&mgr, b2);
    TEST_ASSERT(ret == HFSSS_OK,
                "block-matrix: reserving already reserved block is idempotent");

    block_mark_page_invalid(&mgr, b0->channel, b0->chip, b0->die,
                            b0->plane, b0->block_id);
    TEST_ASSERT(block_get_invalid_page_count(b0) >= 2,
                "block-matrix: mark_page_invalid increments invalid count");
    block_mark_page_invalid(&mgr, 99, 0, 0, 0, 0);
    TEST_ASSERT(block_mark_bad(&mgr, b0) == HFSSS_OK &&
                b0->state == FTL_BLOCK_BAD,
                "block-matrix: closed block can be marked bad");
    TEST_ASSERT(block_free(&mgr, b0) == HFSSS_OK &&
                b0->state == FTL_BLOCK_FREE,
                "block-matrix: block_free handles BAD/default state");

    block_mgr_cleanup(&mgr);
}

/*
 * test_gc_flush_dst_closes_block — verify that gc_flush_dst closes the
 * persistent GC destination block (ctx->dst_block becomes NULL) and moves
 * the block from the open list to the closed list.
 *
 * The test exercises gc_flush_dst at the FTL level: after running enough
 * writes to trigger at least one GC cycle, call ftl_flush (which internally
 * calls gc_flush_dst) and check that the gc_ctx's dst_block pointer is NULL
 * and the block_mgr's closed_blocks count increased.
 */
static void test_gc_flush_dst_closes_block(void)
{
    printf("\n=== gc_flush_dst closes persistent GC destination block ===\n");

    /*
     * Geometry: 1ch × 1chip × 1die × 1plane × 16blk × 4pg.
     * No factory-bad blocks (16 blocks, blocks_per_plane-10=6, range 11..5
     * is empty so the bad-block formula never fires).
     * gc_threshold=3 so GC fires when free_blocks <= 3.
     */
#define GFDT_CH    1
#define GFDT_CHIP  1
#define GFDT_DIE   1
#define GFDT_PLANE 1
#define GFDT_BLKS  16
#define GFDT_PGS   4
#define GFDT_PGSZ  4096

    struct media_ctx    media;
    struct hal_nand_dev nand;
    struct hal_ctx      hal;
    struct ftl_ctx      ftl;
    u8 wbuf[GFDT_PGSZ];
    int ret;

    struct media_config mcfg;
    struct ftl_config   fcfg;

    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.channel_count      = GFDT_CH;
    mcfg.chips_per_channel  = GFDT_CHIP;
    mcfg.dies_per_chip      = GFDT_DIE;
    mcfg.planes_per_die     = GFDT_PLANE;
    mcfg.blocks_per_plane   = GFDT_BLKS;
    mcfg.pages_per_block    = GFDT_PGS;
    mcfg.page_size          = GFDT_PGSZ;
    mcfg.spare_size         = 64;
    mcfg.nand_type          = NAND_TYPE_TLC;

    ret = media_init(&media, &mcfg);
    TEST_ASSERT(ret == HFSSS_OK, "gc-flush-dst: media_init should succeed");
    if (ret != HFSSS_OK) return;

    ret = hal_nand_dev_init(&nand, GFDT_CH, GFDT_CHIP, GFDT_DIE, GFDT_PLANE,
                             GFDT_BLKS, GFDT_PGS, GFDT_PGSZ, 64, &media);
    TEST_ASSERT(ret == HFSSS_OK, "gc-flush-dst: hal_nand_dev_init should succeed");
    if (ret != HFSSS_OK) { media_cleanup(&media); return; }

    ret = hal_init(&hal, &nand);
    TEST_ASSERT(ret == HFSSS_OK, "gc-flush-dst: hal_init should succeed");
    if (ret != HFSSS_OK) { hal_nand_dev_cleanup(&nand); media_cleanup(&media); return; }

    memset(&fcfg, 0, sizeof(fcfg));
    fcfg.total_lbas         = (u64)(GFDT_CH * GFDT_CHIP * GFDT_DIE * GFDT_PLANE *
                                    GFDT_BLKS * GFDT_PGS);
    fcfg.page_size          = GFDT_PGSZ;
    fcfg.pages_per_block    = GFDT_PGS;
    fcfg.blocks_per_plane   = GFDT_BLKS;
    fcfg.planes_per_die     = GFDT_PLANE;
    fcfg.dies_per_chip      = GFDT_DIE;
    fcfg.chips_per_channel  = GFDT_CHIP;
    fcfg.channel_count      = GFDT_CH;
    fcfg.op_ratio           = 0;
    fcfg.gc_policy          = GC_POLICY_GREEDY;
    fcfg.gc_threshold       = 3;
    fcfg.gc_hiwater         = 6;
    fcfg.gc_lowater         = 1;

    ret = ftl_init(&ftl, &fcfg, &hal);
    TEST_ASSERT(ret == HFSSS_OK, "gc-flush-dst: ftl_init should succeed");
    if (ret != HFSSS_OK) {
        hal_cleanup(&hal);
        hal_nand_dev_cleanup(&nand);
        media_cleanup(&media);
        return;
    }

    /*
     * Flood the device with two passes of writes so GC is forced to run and
     * allocate a persistent destination block (ctx->gc.dst_block).
     */
    u64 total_lbas = fcfg.total_lbas;
    for (int pass = 0; pass < 2; pass++) {
        for (u64 lba = 0; lba < total_lbas; lba++) {
            memset(wbuf, (int)(lba + pass), sizeof(wbuf));
            ftl_write(&ftl, lba, GFDT_PGSZ, wbuf); /* ignore NOSPC */
        }
    }

    /*
     * After writing, check how many GC cycles occurred.  If GC ran, it
     * likely left dst_block open.  We verify by inspecting the gc_ctx
     * directly before and after ftl_flush.
     */
    struct ftl_stats stats_before;
    ftl_get_stats(&ftl, &stats_before);
    printf("  [INFO] gc_cycles before flush: %llu\n",
           (unsigned long long)stats_before.gc_count);

    bool dst_was_open_before_flush = (ftl.gc.dst_block != NULL);
    u64 closed_before = ftl.block_mgr.closed_blocks;

    /*
     * ftl_flush calls gc_flush_dst internally.  After the call:
     *   - ftl.gc.dst_block must be NULL.
     *   - If a destination block was open, closed_blocks must increase by 1.
     */
    ret = ftl_flush(&ftl);
    TEST_ASSERT(ret == HFSSS_OK, "gc-flush-dst: ftl_flush should succeed");

    TEST_ASSERT(ftl.gc.dst_block == NULL,
                "gc-flush-dst: gc_ctx.dst_block must be NULL after ftl_flush");

    if (dst_was_open_before_flush) {
        u64 closed_after = ftl.block_mgr.closed_blocks;
        printf("  [INFO] closed_blocks before=%llu after=%llu\n",
               (unsigned long long)closed_before,
               (unsigned long long)closed_after);
        TEST_ASSERT(closed_after == closed_before + 1,
                    "gc-flush-dst: closed_blocks must increase by 1 when dst_block is flushed");
    } else {
        printf("  [INFO] no open dst_block before flush "
               "(GC may not have run or already filled it); "
               "testing gc_flush_dst via gc_ctx directly\n");

        /*
         * If no destination block was left open after the write phase,
         * verify gc_flush_dst's contract directly on a fresh manager/gc_ctx
         * pair without going through the full FTL stack.
         */
        struct block_mgr mgr2;
        struct gc_ctx    gc2;

        ret = block_mgr_init(&mgr2, 1, 1, 1, 1, 8);
        TEST_ASSERT(ret == HFSSS_OK, "gc-flush-dst-direct: block_mgr_init should succeed");

        ret = gc_init(&gc2, GC_POLICY_GREEDY, 2, 6, 1);
        TEST_ASSERT(ret == HFSSS_OK, "gc-flush-dst-direct: gc_init should succeed");

        /* Simulate GC having allocated an open destination block. */
        struct block_desc *dst = block_alloc(&mgr2);
        TEST_ASSERT(dst != NULL, "gc-flush-dst-direct: block_alloc for simulated dst should succeed");

        if (dst) {
            gc2.dst_block = dst;
            gc2.dst_page  = 2;

            u64 closed_before2 = mgr2.closed_blocks;

            gc_flush_dst(&gc2, &mgr2);

            TEST_ASSERT(gc2.dst_block == NULL,
                        "gc-flush-dst-direct: dst_block must be NULL after gc_flush_dst");
            TEST_ASSERT(gc2.dst_page == 0,
                        "gc-flush-dst-direct: dst_page must be 0 after gc_flush_dst");
            TEST_ASSERT(dst->state == FTL_BLOCK_CLOSED,
                        "gc-flush-dst-direct: flushed dst block state must be FTL_BLOCK_CLOSED");
            TEST_ASSERT(mgr2.closed_blocks == closed_before2 + 1,
                        "gc-flush-dst-direct: closed_blocks must increase by 1 after flush");
        }

        /* Second call with no open dst must be a no-op. */
        u64 closed_noop = mgr2.closed_blocks;
        gc_flush_dst(&gc2, &mgr2);
        TEST_ASSERT(mgr2.closed_blocks == closed_noop,
                    "gc-flush-dst-direct: second gc_flush_dst call must be a no-op");

        gc_cleanup(&gc2);
        block_mgr_cleanup(&mgr2);
    }

    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);
    media_cleanup(&media);

#undef GFDT_CH
#undef GFDT_CHIP
#undef GFDT_DIE
#undef GFDT_PLANE
#undef GFDT_BLKS
#undef GFDT_PGS
#undef GFDT_PGSZ
}

static void test_ecc_direct_paths(void)
{
    printf("\n=== ECC Direct Path Tests ===\n");

    struct ecc_ctx ecc;
    u8 data[4096];
    u8 codeword[4096 + 64];
    u8 decoded[4096];
    int ret;

    memset(data, 0x5A, sizeof(data));
    memset(codeword, 0xFF, sizeof(codeword));
    memset(decoded, 0, sizeof(decoded));

    TEST_ASSERT(ecc_init(NULL, ECC_BCH) == HFSSS_ERR_INVAL,
                "ecc_init rejects NULL ctx");

    ret = ecc_init(&ecc, ECC_LDPC);
    TEST_ASSERT(ret == HFSSS_OK, "ecc_init succeeds");
    TEST_ASSERT(ecc.type == ECC_LDPC, "ecc stores selected type");
    TEST_ASSERT(ecc.data_size == 4096, "ecc data size initialized");
    TEST_ASSERT(ecc.parity_size == 64, "ecc parity size initialized");
    TEST_ASSERT(ecc.correctable_bits == 40, "ecc correctable bits initialized");

    TEST_ASSERT(ecc_encode(NULL, data, codeword) == HFSSS_ERR_INVAL,
                "ecc_encode rejects NULL ctx");
    TEST_ASSERT(ecc_encode(&ecc, NULL, codeword) == HFSSS_ERR_INVAL,
                "ecc_encode rejects NULL data");
    TEST_ASSERT(ecc_encode(&ecc, data, NULL) == HFSSS_ERR_INVAL,
                "ecc_encode rejects NULL codeword");

    ret = ecc_encode(&ecc, data, codeword);
    TEST_ASSERT(ret == HFSSS_OK, "ecc_encode succeeds");
    TEST_ASSERT(memcmp(codeword, data, sizeof(data)) == 0,
                "ecc_encode copies data payload");

    bool parity_zero = true;
    for (u32 i = 0; i < ecc.parity_size; i++) {
        if (codeword[ecc.data_size + i] != 0) {
            parity_zero = false;
            break;
        }
    }
    TEST_ASSERT(parity_zero, "ecc_encode zeroes parity placeholder");

    TEST_ASSERT(ecc_decode(NULL, codeword, decoded) == HFSSS_ERR_INVAL,
                "ecc_decode rejects NULL ctx");
    TEST_ASSERT(ecc_decode(&ecc, NULL, decoded) == HFSSS_ERR_INVAL,
                "ecc_decode rejects NULL codeword");
    TEST_ASSERT(ecc_decode(&ecc, codeword, NULL) == HFSSS_ERR_INVAL,
                "ecc_decode rejects NULL data");

    ret = ecc_decode(&ecc, codeword, decoded);
    TEST_ASSERT(ret == HFSSS_OK, "ecc_decode succeeds");
    TEST_ASSERT(memcmp(decoded, data, sizeof(data)) == 0,
                "ecc_decode restores payload");

    ecc_cleanup(NULL);
    ecc_cleanup(&ecc);
    TEST_ASSERT(ecc.data_size == 0 && ecc.parity_size == 0,
                "ecc_cleanup clears context");
}

static void test_wear_level_direct_paths(void)
{
    printf("\n=== Wear-Level Direct Path Tests ===\n");

    struct wear_level_ctx wl;
    struct block_mgr mgr;
    int ret;

    TEST_ASSERT(wear_level_init(NULL) == HFSSS_ERR_INVAL,
                "wear_level_init rejects NULL ctx");

    ret = wear_level_init(&wl);
    TEST_ASSERT(ret == HFSSS_OK, "wear_level_init succeeds");
    TEST_ASSERT(wl.enabled == 1, "wear leveling enabled by default");
    TEST_ASSERT(wl.static_enabled == 1, "static wear leveling enabled by default");
    TEST_ASSERT(wl.static_threshold == 100, "default static threshold initialized");
    TEST_ASSERT(wl.wear_alert_threshold == WEAR_ALERT_THRESHOLD,
                "default alert threshold initialized");
    TEST_ASSERT(wl.wear_critical_threshold == WEAR_CRITICAL_THRESHOLD,
                "default critical threshold initialized");

    TEST_ASSERT(wear_level_set_static_threshold(NULL, 10) == HFSSS_ERR_INVAL,
                "static threshold rejects NULL ctx");
    TEST_ASSERT(wear_level_set_static_threshold(&wl, 7) == HFSSS_OK,
                "static threshold update succeeds");
    TEST_ASSERT(wl.static_threshold == 7, "static threshold stored");

    TEST_ASSERT(wear_level_set_alert_threshold(NULL, 80, 90) == HFSSS_ERR_INVAL,
                "alert threshold rejects NULL ctx");
    TEST_ASSERT(wear_level_set_alert_threshold(&wl, 101, 101) == HFSSS_ERR_INVAL,
                "alert threshold rejects percentages above 100");
    TEST_ASSERT(wear_level_set_alert_threshold(&wl, 90, 80) == HFSSS_ERR_INVAL,
                "alert threshold rejects critical below alert");
    TEST_ASSERT(wear_level_set_alert_threshold(&wl, 50, 75) == HFSSS_OK,
                "alert threshold update succeeds");

    TEST_ASSERT(!wear_level_should_run_static(NULL, 100000000000ULL, 20, 1),
                "static check rejects NULL ctx");
    wl.enabled = 0;
    TEST_ASSERT(!wear_level_should_run_static(&wl, 100000000000ULL, 20, 1),
                "static check respects disabled wear leveling");
    wl.enabled = 1;
    wl.static_enabled = 0;
    TEST_ASSERT(!wear_level_should_run_static(&wl, 100000000000ULL, 20, 1),
                "static check respects disabled static wear leveling");
    wl.static_enabled = 1;
    wl.last_static_check_ts = 50000000000ULL;
    TEST_ASSERT(!wear_level_should_run_static(&wl, 60000000000ULL, 20, 1),
                "static check respects interval gate");
    TEST_ASSERT(!wear_level_should_run_static(&wl, 160000000000ULL, 8, 1),
                "static check rejects skew at threshold");
    TEST_ASSERT(wear_level_should_run_static(&wl, 160000000000ULL, 9, 1),
                "static check accepts skew above threshold");

    u64 before_moves = wl.static_move_count;
    ret = wear_level_run_static(&wl, NULL, NULL, NULL);
    TEST_ASSERT(ret == HFSSS_OK, "wear_level_run_static succeeds as placeholder");
    TEST_ASSERT(wl.static_move_count == before_moves + 1,
                "wear_level_run_static increments static move count");
    TEST_ASSERT(wl.last_static_check_ts > 0,
                "wear_level_run_static records check timestamp");

    TEST_ASSERT(wear_level_update_stats(NULL, NULL) == HFSSS_ERR_INVAL,
                "wear stats reject NULL ctx");
    TEST_ASSERT(wear_level_update_stats(&wl, NULL) == HFSSS_ERR_INVAL,
                "wear stats reject NULL block manager");

    ret = block_mgr_init(&mgr, 1, 1, 1, 1, 4);
    TEST_ASSERT(ret == HFSSS_OK, "wear stats block manager init");

    mgr.blocks[0].erase_count = 1;
    mgr.blocks[1].erase_count = 5;
    mgr.blocks[2].erase_count = 9;
    mgr.blocks[3].erase_count = 13;

    ret = wear_level_update_stats(&wl, &mgr);
    TEST_ASSERT(ret == HFSSS_OK, "wear stats update succeeds");
    TEST_ASSERT(wear_level_get_min_erase(&wl) == 1, "wear min erase tracked");
    TEST_ASSERT(wear_level_get_max_erase(&wl) == 13, "wear max erase tracked");
    TEST_ASSERT(wear_level_get_avg_erase(&wl) == 7, "wear avg erase tracked");

    TEST_ASSERT(wear_level_check_wear(NULL, &mgr, 100) == WEAR_ALERT_NONE,
                "wear check rejects NULL ctx");
    TEST_ASSERT(wear_level_check_wear(&wl, NULL, 100) == WEAR_ALERT_NONE,
                "wear check rejects NULL block manager");
    TEST_ASSERT(wear_level_check_wear(&wl, &mgr, 0) == WEAR_ALERT_NONE,
                "wear check rejects zero max PE cycles");

    wl.wear_monitoring_enabled = false;
    TEST_ASSERT(wear_level_check_wear(&wl, &mgr, 10) == WEAR_ALERT_NONE,
                "wear check respects disabled monitoring");
    wl.wear_monitoring_enabled = true;

    wear_level_set_alert_threshold(&wl, 50, 90);
    mgr.blocks[2].erase_count = 60;
    mgr.blocks[3].erase_count = 60;
    TEST_ASSERT(wear_level_check_wear(&wl, &mgr, 100) == WEAR_ALERT_WARNING,
                "wear check returns warning at alert threshold");
    TEST_ASSERT(wear_level_get_alert_count(&wl) == 1,
                "wear warning count increments");

    mgr.blocks[3].erase_count = 95;
    TEST_ASSERT(wear_level_check_wear(&wl, &mgr, 100) == WEAR_ALERT_CRITICAL,
                "wear check returns critical at critical threshold");
    TEST_ASSERT(wear_level_get_critical_alert_count(&wl) == 1,
                "wear critical count increments");

    block_mgr_cleanup(&mgr);
    wear_level_cleanup(NULL);
    wear_level_cleanup(&wl);
    TEST_ASSERT(wl.enabled == 0 && wl.static_threshold == 0,
                "wear_level_cleanup clears context");
}

/* GC Tests */
static int test_gc(void)
{
    printf("\n=== GC Tests ===\n");

    struct gc_ctx ctx;
    int ret;

    ret = gc_init(&ctx, GC_POLICY_GREEDY, 5, 10, 2);
    TEST_ASSERT(ret == HFSSS_OK, "gc_init should succeed");

    /* Test initial stats */
    u64 gc_count, moved_pages, reclaimed_blocks, gc_write_pages;
    gc_get_stats(&ctx, &gc_count, &moved_pages, &reclaimed_blocks, &gc_write_pages);
    TEST_ASSERT(gc_count == 0, "initial gc_count should be 0");
    TEST_ASSERT(moved_pages == 0, "initial moved_pages should be 0");
    TEST_ASSERT(reclaimed_blocks == 0, "initial reclaimed_blocks should be 0");

    /* Test should trigger */
    TEST_ASSERT(gc_should_trigger(&ctx, 3) == true, "should trigger when free <= threshold");
    TEST_ASSERT(gc_should_trigger(&ctx, 10) == false, "should not trigger when free > threshold");

    struct block_mgr mgr;
    ret = block_mgr_init(&mgr, 1, 1, 1, 1, 2);
    TEST_ASSERT(ret == HFSSS_OK, "gc_run empty-manager block_mgr_init should succeed");
    if (ret == HFSSS_OK) {
        TEST_ASSERT(gc_run(&ctx, &mgr, NULL, NULL) == HFSSS_ERR_NOENT,
                    "gc_run should return NOENT when no closed victim exists");
        ctx.running = true;
        TEST_ASSERT(gc_run(&ctx, &mgr, NULL, NULL) == HFSSS_ERR_BUSY,
                    "gc_run should reject a concurrent run");
        ctx.running = false;
        block_mgr_cleanup(&mgr);
    }

    gc_cleanup(&ctx);

    /* Test NULL handling */
    TEST_ASSERT(gc_init(NULL, GC_POLICY_GREEDY, 5, 10, 2) == HFSSS_ERR_INVAL,
                "gc_init with NULL should fail");
    gc_cleanup(NULL);
    gc_get_stats(NULL, NULL, NULL, NULL, NULL);
    TEST_ASSERT(gc_run(NULL, NULL, NULL, NULL) == HFSSS_ERR_INVAL,
                "gc_run with NULL ctx should fail");

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

static union ppn test_make_ppn(u32 channel, u32 chip, u32 die, u32 plane,
                               u32 block, u32 page)
{
    union ppn ppn;

    ppn.raw = 0;
    ppn.bits.channel = channel;
    ppn.bits.chip = chip;
    ppn.bits.die = die;
    ppn.bits.plane = plane;
    ppn.bits.block = block;
    ppn.bits.page = page;
    return ppn;
}

static void test_gc_run_relocates_mapping_ctx_pages(void)
{
    struct media_config media_config;
    struct media_ctx media_ctx;
    struct hal_nand_dev nand_dev;
    struct hal_ctx hal_ctx;
    struct block_mgr mgr;
    struct mapping_ctx map;
    struct gc_ctx gc;
    struct block_desc *victim = NULL;
    u8 page_buf[4096];
    u8 read_buf[4096];
    u8 spare[64];
    int ret;

    printf("\n=== gc_run relocates mapping_ctx live pages ===\n");

    memset(&media_config, 0, sizeof(media_config));
    media_config.channel_count = 1;
    media_config.chips_per_channel = 1;
    media_config.dies_per_chip = 1;
    media_config.planes_per_die = 1;
    media_config.blocks_per_plane = 4;
    media_config.pages_per_block = 4;
    media_config.page_size = sizeof(page_buf);
    media_config.spare_size = sizeof(spare);
    media_config.nand_type = NAND_TYPE_TLC;

    ret = media_init(&media_ctx, &media_config);
    TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: media_init succeeds");
    ret = hal_nand_dev_init(&nand_dev, 1, 1, 1, 1, 4, 4,
                            sizeof(page_buf), sizeof(spare), &media_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: hal_nand_dev_init succeeds");
    ret = hal_init(&hal_ctx, &nand_dev);
    TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: hal_init succeeds");
    ret = block_mgr_init(&mgr, 1, 1, 1, 1, 4);
    TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: block_mgr_init succeeds");
    ret = mapping_init(&map, 8, 64);
    TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: mapping_init succeeds");
    ret = gc_init(&gc, GC_POLICY_GREEDY, 1, 2, 0);
    TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: gc_init succeeds");

    victim = block_alloc_for_lane(&mgr, 0, 0, 0, 0);
    TEST_ASSERT(victim != NULL, "gc-relocate: victim allocation succeeds");
    if (victim) {
        for (u32 page = 0; page < 2; page++) {
            memset(page_buf, (int)(0x61 + page), sizeof(page_buf));
            memset(spare, 0xFF, sizeof(spare));
            ret = hal_nand_program_sync(&hal_ctx, 0, 0, 0, 0,
                                        victim->block_id, page,
                                        page_buf, spare);
            TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: seed victim page succeeds");
            ret = mapping_insert(&map, page,
                                 test_make_ppn(0, 0, 0, 0,
                                               victim->block_id, page));
            TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: mapping insert succeeds");
        }
        atomic_store(&victim->valid_page_count, 2);
        atomic_store(&victim->invalid_page_count, 2);
        ret = block_mark_closed(&mgr, victim);
        TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: victim close succeeds");
    }

    ret = gc_run(&gc, &mgr, &map, &hal_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: gc_run succeeds");
    TEST_ASSERT(victim && victim->state == FTL_BLOCK_FREE,
                "gc-relocate: victim returns to free pool");
    TEST_ASSERT(gc.dst_block != NULL && gc.dst_page == 2,
                "gc-relocate: destination block remains open at next page");

    for (u32 lba = 0; lba < 2; lba++) {
        union ppn ppn;
        ret = mapping_l2p(&map, lba, &ppn);
        TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: relocated LBA remains mapped");
        TEST_ASSERT(victim && ppn.bits.block != victim->block_id,
                    "gc-relocate: relocated LBA no longer points at victim");
        memset(read_buf, 0, sizeof(read_buf));
        memset(spare, 0, sizeof(spare));
        ret = hal_nand_read_sync(&hal_ctx, ppn.bits.channel, ppn.bits.chip,
                                 ppn.bits.die, ppn.bits.plane,
                                 ppn.bits.block, ppn.bits.page,
                                 read_buf, spare);
        TEST_ASSERT(ret == HFSSS_OK, "gc-relocate: relocated page reads back");
        memset(page_buf, (int)(0x61 + lba), sizeof(page_buf));
        TEST_ASSERT(memcmp(read_buf, page_buf, sizeof(read_buf)) == 0,
                    "gc-relocate: relocated data matches source");
    }

    u64 gc_count = 0, moved_pages = 0, reclaimed_blocks = 0, gc_write_pages = 0;
    gc_get_stats(&gc, &gc_count, &moved_pages, &reclaimed_blocks, &gc_write_pages);
    TEST_ASSERT(gc_count == 1, "gc-relocate: gc_count increments");
    TEST_ASSERT(moved_pages == 2, "gc-relocate: moved_pages counts live pages");
    TEST_ASSERT(reclaimed_blocks == 1, "gc-relocate: reclaimed_blocks increments");
    TEST_ASSERT(gc_write_pages == 2, "gc-relocate: gc_write_pages counts relocated writes");

    gc_cleanup(&gc);
    mapping_cleanup(&map);
    block_mgr_cleanup(&mgr);
    hal_cleanup(&hal_ctx);
    hal_nand_dev_cleanup(&nand_dev);
    media_cleanup(&media_ctx);
}

static void test_gc_run_without_hal_invalidates_victim_mappings(void)
{
    struct block_mgr mgr;
    struct mapping_ctx map;
    struct gc_ctx gc;
    struct block_desc *victim;
    int ret;

    printf("\n=== gc_run without HAL invalidates victim mappings ===\n");

    ret = block_mgr_init(&mgr, 1, 1, 1, 1, 3);
    TEST_ASSERT(ret == HFSSS_OK, "gc-nohal: block_mgr_init succeeds");
    ret = mapping_init(&map, 4, 16);
    TEST_ASSERT(ret == HFSSS_OK, "gc-nohal: mapping_init succeeds");
    ret = gc_init(&gc, GC_POLICY_GREEDY, 1, 2, 0);
    TEST_ASSERT(ret == HFSSS_OK, "gc-nohal: gc_init succeeds");

    victim = block_alloc_for_lane(&mgr, 0, 0, 0, 0);
    TEST_ASSERT(victim != NULL, "gc-nohal: victim allocation succeeds");
    if (victim) {
        ret = mapping_insert(&map, 0,
                             test_make_ppn(0, 0, 0, 0,
                                           victim->block_id, 0));
        TEST_ASSERT(ret == HFSSS_OK, "gc-nohal: victim mapping insert succeeds");
        atomic_store(&victim->valid_page_count, 1);
        atomic_store(&victim->invalid_page_count, 3);
        ret = block_mark_closed(&mgr, victim);
        TEST_ASSERT(ret == HFSSS_OK, "gc-nohal: victim close succeeds");
    }

    ret = gc_run(&gc, &mgr, &map, NULL);
    TEST_ASSERT(ret == HFSSS_OK, "gc-nohal: gc_run succeeds");
    TEST_ASSERT(mapping_l2p(&map, 0, &(union ppn){0}) == HFSSS_ERR_NOENT,
                "gc-nohal: mapping into victim is removed");
    TEST_ASSERT(victim && victim->state == FTL_BLOCK_FREE,
                "gc-nohal: victim returns to free pool without HAL erase");

    u64 gc_count = 0, moved_pages = 0, reclaimed_blocks = 0, gc_write_pages = 0;
    gc_get_stats(&gc, &gc_count, &moved_pages, &reclaimed_blocks, &gc_write_pages);
    TEST_ASSERT(gc_count == 1, "gc-nohal: gc_count increments");
    TEST_ASSERT(moved_pages == 0, "gc-nohal: moved_pages remains zero");
    TEST_ASSERT(reclaimed_blocks == 1, "gc-nohal: reclaimed_blocks increments");
    TEST_ASSERT(gc_write_pages == 0, "gc-nohal: gc_write_pages remains zero");

    gc_cleanup(&gc);
    mapping_cleanup(&map);
    block_mgr_cleanup(&mgr);
}

static void test_gc_run_mt_relocates_taa_pages_without_dsb(void)
{
    struct media_config media_config;
    struct media_ctx media_ctx;
    struct hal_nand_dev nand_dev;
    struct hal_ctx hal_ctx;
    struct block_mgr mgr;
    struct taa_ctx taa;
    struct gc_ctx gc;
    struct block_desc *victim = NULL;
    u8 page_buf[4096];
    u8 read_buf[4096];
    u8 spare[64];
    int ret;

    printf("\n=== gc_run_mt relocates TAA live pages without DSB ===\n");

    memset(&media_config, 0, sizeof(media_config));
    media_config.channel_count = 1;
    media_config.chips_per_channel = 1;
    media_config.dies_per_chip = 1;
    media_config.planes_per_die = 1;
    media_config.blocks_per_plane = 4;
    media_config.pages_per_block = 4;
    media_config.page_size = sizeof(page_buf);
    media_config.spare_size = sizeof(spare);
    media_config.nand_type = NAND_TYPE_TLC;

    ret = media_init(&media_ctx, &media_config);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: media_init succeeds");
    ret = hal_nand_dev_init(&nand_dev, 1, 1, 1, 1, 4, 4,
                            sizeof(page_buf), sizeof(spare), &media_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: hal_nand_dev_init succeeds");
    ret = hal_init(&hal_ctx, &nand_dev);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: hal_init succeeds");
    ret = block_mgr_init(&mgr, 1, 1, 1, 1, 4);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: block_mgr_init succeeds");
    ret = taa_init(&taa, 8, 64, 2);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: taa_init succeeds");
    ret = gc_init(&gc, GC_POLICY_GREEDY, 1, 2, 0);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: gc_init succeeds");

    victim = block_alloc_for_lane(&mgr, 0, 0, 0, 0);
    TEST_ASSERT(victim != NULL, "gc-mt-legacy: victim allocation succeeds");
    if (victim) {
        for (u32 page = 0; page < 3; page++) {
            memset(page_buf, (int)(0x71 + page), sizeof(page_buf));
            memset(spare, 0xFF, sizeof(spare));
            ret = hal_nand_program_sync(&hal_ctx, 0, 0, 0, 0,
                                        victim->block_id, page,
                                        page_buf, spare);
            TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: seed victim page succeeds");
            ret = taa_insert(&taa, page,
                             test_make_ppn(0, 0, 0, 0,
                                           victim->block_id, page));
            TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: TAA insert succeeds");
        }
        atomic_store(&victim->valid_page_count, 3);
        atomic_store(&victim->invalid_page_count, 1);
        ret = block_mark_closed(&mgr, victim);
        TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: victim close succeeds");
    }

    ret = gc_run_mt(&gc, &mgr, &taa, &hal_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: gc_run_mt succeeds");
    TEST_ASSERT(victim && victim->state == FTL_BLOCK_FREE,
                "gc-mt-legacy: victim returns to free pool");
    TEST_ASSERT(gc.dst_block != NULL && gc.dst_page == 3,
                "gc-mt-legacy: destination block remains open at expected page");

    for (u32 lba = 0; lba < 3; lba++) {
        union ppn ppn;
        ret = taa_lookup(&taa, lba, &ppn);
        TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: relocated LBA remains mapped");
        TEST_ASSERT(victim && ppn.bits.block != victim->block_id,
                    "gc-mt-legacy: relocated LBA no longer points at victim");
        memset(read_buf, 0, sizeof(read_buf));
        memset(spare, 0, sizeof(spare));
        ret = hal_nand_read_sync(&hal_ctx, ppn.bits.channel, ppn.bits.chip,
                                 ppn.bits.die, ppn.bits.plane,
                                 ppn.bits.block, ppn.bits.page,
                                 read_buf, spare);
        TEST_ASSERT(ret == HFSSS_OK, "gc-mt-legacy: relocated page reads back");
        memset(page_buf, (int)(0x71 + lba), sizeof(page_buf));
        TEST_ASSERT(memcmp(read_buf, page_buf, sizeof(read_buf)) == 0,
                    "gc-mt-legacy: relocated data matches source");
    }

    u64 gc_count = 0, moved_pages = 0, reclaimed_blocks = 0, gc_write_pages = 0;
    gc_get_stats(&gc, &gc_count, &moved_pages, &reclaimed_blocks, &gc_write_pages);
    TEST_ASSERT(gc_count == 1, "gc-mt-legacy: gc_count increments");
    TEST_ASSERT(moved_pages == 3, "gc-mt-legacy: moved_pages counts live pages");
    TEST_ASSERT(reclaimed_blocks == 1, "gc-mt-legacy: reclaimed_blocks increments");
    TEST_ASSERT(gc_write_pages == 3, "gc-mt-legacy: gc_write_pages counts relocated writes");

    gc_cleanup(&gc);
    taa_cleanup(&taa);
    block_mgr_cleanup(&mgr);
    hal_cleanup(&hal_ctx);
    hal_nand_dev_cleanup(&nand_dev);
    media_cleanup(&media_ctx);
}

static void test_gc_run_mt_relocates_taa_pages_with_dsb(void)
{
    struct media_config media_config;
    struct media_ctx media_ctx;
    struct hal_nand_dev nand_dev;
    struct hal_ctx hal_ctx;
    struct block_mgr block_mgr;
    struct ftl_dsb_mgr dsb_mgr;
    struct ftl_data_superblock *victim = NULL;
    struct ftl_data_superblock *gc_open = NULL;
    struct block_desc *victim_blocks[FTL_DSB_MAX_MEMBERS] = { NULL };
    struct taa_ctx taa;
    struct gc_ctx gc;
    struct ftl_config ftl_config;
    u8 page_buf[4096];
    u8 read_buf[4096];
    u8 spare[64];
    int ret;

    printf("\n=== gc_run_mt relocates TAA live pages with DSB ===\n");

    memset(&media_config, 0, sizeof(media_config));
    media_config.channel_count = 2;
    media_config.chips_per_channel = 1;
    media_config.dies_per_chip = 1;
    media_config.planes_per_die = 2;
    media_config.blocks_per_plane = 4;
    media_config.pages_per_block = 4;
    media_config.page_size = sizeof(page_buf);
    media_config.spare_size = sizeof(spare);
    media_config.nand_type = NAND_TYPE_TLC;

    ret = media_init(&media_ctx, &media_config);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: media_init succeeds");
    ret = hal_nand_dev_init(&nand_dev, media_config.channel_count,
                            media_config.chips_per_channel,
                            media_config.dies_per_chip,
                            media_config.planes_per_die,
                            media_config.blocks_per_plane,
                            media_config.pages_per_block,
                            media_config.page_size,
                            media_config.spare_size,
                            &media_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: hal_nand_dev_init succeeds");
    ret = hal_init(&hal_ctx, &nand_dev);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: hal_init succeeds");
    ret = block_mgr_init(&block_mgr, media_config.channel_count,
                         media_config.chips_per_channel,
                         media_config.dies_per_chip,
                         media_config.planes_per_die,
                         media_config.blocks_per_plane);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: block_mgr_init succeeds");

    memset(&ftl_config, 0, sizeof(ftl_config));
    ftl_config.total_lbas = 16;
    ftl_config.page_size = media_config.page_size;
    ftl_config.pages_per_block = media_config.pages_per_block;
    ftl_config.blocks_per_plane = media_config.blocks_per_plane;
    ftl_config.planes_per_die = media_config.planes_per_die;
    ftl_config.dies_per_chip = media_config.dies_per_chip;
    ftl_config.chips_per_channel = media_config.chips_per_channel;
    ftl_config.channel_count = media_config.channel_count;
    ftl_config.op_ratio = 10;
    ftl_config.gc_policy = GC_POLICY_GREEDY;
    ftl_config.gc_threshold = 1;
    ftl_config.gc_hiwater = 2;
    ftl_config.gc_lowater = 0;

    ret = dsb_mgr_init(&dsb_mgr, &ftl_config, &block_mgr);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: dsb_mgr_init succeeds");
    ret = taa_init(&taa, 16, 64, 2);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: taa_init succeeds");
    ret = gc_init(&gc, GC_POLICY_GREEDY, 1, 2, 0);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: gc_init succeeds");
    gc_attach_dsb(&gc, &dsb_mgr, &gc_open);

    victim = dsb_alloc_open(&dsb_mgr);
    TEST_ASSERT(victim != NULL, "gc-mt-dsb: victim DSB allocation succeeds");
    if (victim) {
        for (u32 i = 0; i < victim->member_count; i++) {
            struct ftl_dsb_member *member = &victim->members[i];
            union ppn ppn;

            victim_blocks[i] = member->block;
            memset(page_buf, (int)(0x81 + i), sizeof(page_buf));
            memset(spare, 0xFF, sizeof(spare));
            ret = hal_nand_program_sync(&hal_ctx,
                                        member->channel, member->chip,
                                        member->die, member->plane,
                                        member->block->block_id, 0,
                                        page_buf, spare);
            TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: seed victim member page succeeds");

            ppn = test_make_ppn(member->channel, member->chip,
                                member->die, member->plane,
                                member->block->block_id, 0);
            ret = taa_insert(&taa, i, ppn);
            TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: TAA insert succeeds");
            atomic_store(&member->block->valid_page_count, 1);
        }
        atomic_store(&victim->valid_pages, victim->member_count);
        atomic_store(&victim->invalid_pages,
                     victim->member_count * (victim->pages_per_member - 1));
        ret = dsb_close(&dsb_mgr, victim);
        TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: victim DSB close succeeds");
    }

    ret = gc_run_mt(&gc, &block_mgr, &taa, &hal_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: gc_run_mt succeeds");
    TEST_ASSERT(victim && victim->state == FTL_DSB_FREE,
                "gc-mt-dsb: victim DSB returns to free list");
    TEST_ASSERT(gc_open != NULL, "gc-mt-dsb: destination DSB remains open");
    if (gc_open) {
        TEST_ASSERT(atomic_load(&gc_open->valid_pages) == 4,
                    "gc-mt-dsb: destination DSB tracks moved pages");
    }

    for (u32 lba = 0; lba < 4; lba++) {
        union ppn ppn;
        struct block_desc *block;

        ret = taa_lookup(&taa, lba, &ppn);
        TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: relocated LBA remains mapped");
        TEST_ASSERT(victim_blocks[lba] &&
                    ppn.bits.block != victim_blocks[lba]->block_id,
                    "gc-mt-dsb: relocated LBA leaves victim block");
        block = block_find_by_coords(&block_mgr, ppn.bits.channel,
                                     ppn.bits.chip, ppn.bits.die,
                                     ppn.bits.plane, ppn.bits.block);
        TEST_ASSERT(block != NULL && block->dsb_id != 0,
                    "gc-mt-dsb: relocated page lands on DSB block");
        memset(read_buf, 0, sizeof(read_buf));
        memset(spare, 0, sizeof(spare));
        ret = hal_nand_read_sync(&hal_ctx, ppn.bits.channel, ppn.bits.chip,
                                 ppn.bits.die, ppn.bits.plane,
                                 ppn.bits.block, ppn.bits.page,
                                 read_buf, spare);
        TEST_ASSERT(ret == HFSSS_OK, "gc-mt-dsb: relocated page reads back");
        memset(page_buf, (int)(0x81 + lba), sizeof(page_buf));
        TEST_ASSERT(memcmp(read_buf, page_buf, sizeof(read_buf)) == 0,
                    "gc-mt-dsb: relocated data matches source");
    }

    for (u32 i = 0; i < 4; i++) {
        TEST_ASSERT(victim_blocks[i] &&
                    victim_blocks[i]->state == FTL_BLOCK_FREE,
                    "gc-mt-dsb: erased victim member block returns free");
    }

    u64 gc_count = 0, moved_pages = 0, reclaimed_blocks = 0, gc_write_pages = 0;
    gc_get_stats(&gc, &gc_count, &moved_pages, &reclaimed_blocks,
                 &gc_write_pages);
    TEST_ASSERT(gc_count == 1, "gc-mt-dsb: gc_count increments");
    TEST_ASSERT(moved_pages == 4, "gc-mt-dsb: moved_pages counts live pages");
    TEST_ASSERT(reclaimed_blocks == 4,
                "gc-mt-dsb: reclaimed_blocks counts DSB member blocks");
    TEST_ASSERT(gc_write_pages == 4,
                "gc-mt-dsb: gc_write_pages counts relocated writes");

    gc_cleanup(&gc);
    taa_cleanup(&taa);
    dsb_mgr_cleanup(&dsb_mgr);
    block_mgr_cleanup(&block_mgr);
    hal_cleanup(&hal_ctx);
    hal_nand_dev_cleanup(&nand_dev);
    media_cleanup(&media_ctx);
}

static void test_error_direct_paths(void)
{
    struct error_ctx err;
    int ret;

    printf("\n=== Error Direct Path Tests ===\n");

    TEST_ASSERT(error_init(NULL) == HFSSS_ERR_INVAL,
                "error_init rejects NULL ctx");
    ret = error_init(&err);
    TEST_ASSERT(ret == HFSSS_OK, "error_init succeeds");
    TEST_ASSERT(err.read_retry_count == 0, "error retry count starts at zero");
    TEST_ASSERT(err.write_verify_failure == 0,
                "error write verify failure count starts at zero");

    TEST_ASSERT(error_read_retry_attempt(NULL) == HFSSS_ERR_INVAL,
                "read retry attempt rejects NULL ctx");
    TEST_ASSERT(error_read_retry_success(NULL) == HFSSS_ERR_INVAL,
                "read retry success rejects NULL ctx");
    TEST_ASSERT(error_write_verify_attempt(NULL) == HFSSS_ERR_INVAL,
                "write verify attempt rejects NULL ctx");
    TEST_ASSERT(error_write_verify_failure(NULL) == HFSSS_ERR_INVAL,
                "write verify failure rejects NULL ctx");

    TEST_ASSERT(error_read_retry_attempt(&err) == HFSSS_OK,
                "read retry attempt increments");
    TEST_ASSERT(error_read_retry_success(&err) == HFSSS_OK,
                "read retry success increments");
    TEST_ASSERT(error_write_verify_attempt(&err) == HFSSS_OK,
                "write verify attempt increments");
    TEST_ASSERT(error_write_verify_failure(&err) == HFSSS_OK,
                "write verify failure increments");
    TEST_ASSERT(err.read_retry_count == 1, "read retry attempt count tracked");
    TEST_ASSERT(err.read_retry_success == 1, "read retry success count tracked");
    TEST_ASSERT(err.write_verify_count == 1, "write verify count tracked");
    TEST_ASSERT(err.write_verify_failure == 1,
                "write verify failure count tracked");

    error_cleanup(NULL);
    error_cleanup(&err);
    TEST_ASSERT(err.read_retry_count == 0, "error_cleanup clears retry count");
    TEST_ASSERT(err.write_verify_failure == 0,
                "error_cleanup clears write verify failures");
}

/* FTL Tests */
static int test_ftl(void)
{
    printf("\n=== FTL Tests ===\n");

    struct media_ctx media_ctx;
    struct media_config media_config;
    struct hal_nand_dev nand_dev;
    struct hal_ctx hal_ctx;
    struct ftl_ctx ftl_ctx;
    struct ftl_config ftl_config;
    int ret;

    /* Initialize media layer */
    memset(&media_config, 0, sizeof(media_config));
    media_config.channel_count = 2;
    media_config.chips_per_channel = 1;
    media_config.dies_per_chip = 1;
    media_config.planes_per_die = 2;
    media_config.blocks_per_plane = 20;
    media_config.pages_per_block = 8;
    media_config.page_size = 4096;
    media_config.spare_size = 64;
    media_config.nand_type = NAND_TYPE_TLC;

    ret = media_init(&media_ctx, &media_config);
    TEST_ASSERT(ret == HFSSS_OK, "media_init should succeed");

    /* Initialize HAL NAND device */
    ret = hal_nand_dev_init(&nand_dev, media_config.channel_count,
                            media_config.chips_per_channel,
                            media_config.dies_per_chip,
                            media_config.planes_per_die,
                            media_config.blocks_per_plane,
                            media_config.pages_per_block,
                            media_config.page_size,
                            media_config.spare_size,
                            &media_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "hal_nand_dev_init should succeed");

    /* Initialize HAL */
    ret = hal_init(&hal_ctx, &nand_dev);
    TEST_ASSERT(ret == HFSSS_OK, "hal_init should succeed");

    /* Initialize FTL config */
    memset(&ftl_config, 0, sizeof(ftl_config));
    ftl_config.total_lbas = 1024;
    ftl_config.page_size = media_config.page_size;
    ftl_config.pages_per_block = media_config.pages_per_block;
    ftl_config.blocks_per_plane = media_config.blocks_per_plane;
    ftl_config.planes_per_die = media_config.planes_per_die;
    ftl_config.dies_per_chip = media_config.dies_per_chip;
    ftl_config.chips_per_channel = media_config.chips_per_channel;
    ftl_config.channel_count = media_config.channel_count;
    ftl_config.op_ratio = 10;
    ftl_config.gc_policy = GC_POLICY_GREEDY;
    ftl_config.gc_threshold = 5;
    ftl_config.gc_hiwater = 10;
    ftl_config.gc_lowater = 2;

    /* Initialize FTL */
    ret = ftl_init(&ftl_ctx, &ftl_config, &hal_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "ftl_init should succeed");
    TEST_ASSERT(ftl_ctx.backend_sched.channel_thread_count == ftl_config.channel_count,
                "ftl_init creates one backend scheduler worker per channel");
    TEST_ASSERT(ftl_ctx.dsb_mgr.enabled == true,
                "ftl_init enables data superblock manager");
    TEST_ASSERT(ftl_ctx.dsb_mgr.target_width == 4,
                "ftl_init configures DSB target width from backend lanes");

    /* Test write */
    u8 write_data[4096];
    memset(write_data, 0xAA, sizeof(write_data));

    ret = ftl_write(&ftl_ctx, 0, 4096, write_data);
    TEST_ASSERT(ret == HFSSS_OK, "ftl_write should succeed");

    /* Test read back */
    u8 read_data[4096];
    memset(read_data, 0, sizeof(read_data));

    ret = ftl_read(&ftl_ctx, 0, 4096, read_data);
    TEST_ASSERT(ret == HFSSS_OK, "ftl_read should succeed");
    TEST_ASSERT(memcmp(read_data, write_data, sizeof(read_data)) == 0,
                "read data should match written data");

    /* Test trim */
    ret = ftl_trim(&ftl_ctx, 0, 4096);
    TEST_ASSERT(ret == HFSSS_OK, "ftl_trim should succeed");

    /* Test flush */
    ret = ftl_flush(&ftl_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "ftl_flush should succeed");

    /* Test stats */
    struct ftl_stats stats;
    ftl_get_stats(&ftl_ctx, &stats);
    TEST_ASSERT(stats.write_count == 1, "write_count should be 1");
    TEST_ASSERT(stats.read_count == 1, "read_count should be 1");
    TEST_ASSERT(stats.trim_count == 1, "trim_count should be 1");

    /* Reset stats */
    ftl_reset_stats(&ftl_ctx);
    ftl_get_stats(&ftl_ctx, &stats);
    TEST_ASSERT(stats.write_count == 0, "write_count should be 0 after reset");

    /* Cleanup */
    ftl_cleanup(&ftl_ctx);

    struct ftl_config bad_ftl_config = ftl_config;
    bad_ftl_config.blocks_per_plane = 0;
    ret = ftl_init(&ftl_ctx, &bad_ftl_config, &hal_ctx);
    TEST_ASSERT(ret != HFSSS_OK, "ftl_init with invalid block geometry should fail");
    TEST_ASSERT(media_ctx.nand->die_ready_notifier == NULL,
                "failed ftl_init should not leave die_ready_notifier installed");
    TEST_ASSERT(media_ctx.nand->die_ready_ctx == NULL,
                "failed ftl_init should not leave die_ready_ctx installed");

    hal_cleanup(&hal_ctx);
    hal_nand_dev_cleanup(&nand_dev);
    media_cleanup(&media_ctx);

    /* Test NULL handling */
    TEST_ASSERT(ftl_init(NULL, &ftl_config, &hal_ctx) == HFSSS_ERR_INVAL,
                "ftl_init with NULL ctx should fail");
    TEST_ASSERT(ftl_init(&ftl_ctx, NULL, &hal_ctx) == HFSSS_ERR_INVAL,
                "ftl_init with NULL config should fail");
    TEST_ASSERT(ftl_init(&ftl_ctx, &ftl_config, NULL) == HFSSS_ERR_INVAL,
                "ftl_init with NULL hal should fail");
    ftl_cleanup(NULL);

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

static void test_ftl_dsb_write_placement_and_accounting(void)
{
    struct media_config media_config;
    struct media_ctx media_ctx;
    struct hal_nand_dev nand_dev;
    struct hal_ctx hal_ctx;
    struct ftl_config ftl_config;
    struct ftl_ctx ftl_ctx;
    u8 write_data[4096];
    u8 read_data[4096];
    u64 dsb_id = 0;
    struct ftl_data_superblock *dsb = NULL;
    bool seen[FTL_DSB_MAX_MEMBERS] = { false };
    int ret;

    printf("\n=== FTL DSB write placement and accounting ===\n");

    memset(&media_config, 0, sizeof(media_config));
    media_config.channel_count = 2;
    media_config.chips_per_channel = 1;
    media_config.dies_per_chip = 2;
    media_config.planes_per_die = 2;
    media_config.blocks_per_plane = 4;
    media_config.pages_per_block = 8;
    media_config.page_size = 4096;
    media_config.spare_size = 128;

    ret = media_init(&media_ctx, &media_config);
    TEST_ASSERT(ret == HFSSS_OK, "dsb-ftl: media_init succeeds");
    ret = hal_nand_dev_init(&nand_dev, media_config.channel_count,
                            media_config.chips_per_channel,
                            media_config.dies_per_chip,
                            media_config.planes_per_die,
                            media_config.blocks_per_plane,
                            media_config.pages_per_block,
                            media_config.page_size,
                            media_config.spare_size,
                            &media_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "dsb-ftl: hal_nand_dev_init succeeds");
    ret = hal_init(&hal_ctx, &nand_dev);
    TEST_ASSERT(ret == HFSSS_OK, "dsb-ftl: hal_init succeeds");

    memset(&ftl_config, 0, sizeof(ftl_config));
    ftl_config.total_lbas = 128;
    ftl_config.page_size = media_config.page_size;
    ftl_config.pages_per_block = media_config.pages_per_block;
    ftl_config.blocks_per_plane = media_config.blocks_per_plane;
    ftl_config.planes_per_die = media_config.planes_per_die;
    ftl_config.dies_per_chip = media_config.dies_per_chip;
    ftl_config.chips_per_channel = media_config.chips_per_channel;
    ftl_config.channel_count = media_config.channel_count;
    ftl_config.op_ratio = 10;
    ftl_config.gc_policy = GC_POLICY_GREEDY;
    ftl_config.gc_threshold = 2;
    ftl_config.gc_hiwater = 4;
    ftl_config.gc_lowater = 1;

    ret = ftl_init(&ftl_ctx, &ftl_config, &hal_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "dsb-ftl: ftl_init succeeds");
    TEST_ASSERT(ftl_ctx.dsb_mgr.target_width == 8,
                "dsb-ftl: target width follows backend lanes");

    for (u64 lba = 0; lba < 8; lba++) {
        memset(write_data, (int)(0x30 + lba), sizeof(write_data));
        ret = ftl_write(&ftl_ctx, lba, sizeof(write_data), write_data);
        TEST_ASSERT(ret == HFSSS_OK, "dsb-ftl: sequential write succeeds");
    }

    for (u64 lba = 0; lba < 8; lba++) {
        union ppn ppn;
        struct block_desc *block;

        ret = ftl_map_l2p(&ftl_ctx, lba, &ppn);
        TEST_ASSERT(ret == HFSSS_OK, "dsb-ftl: mapped LBA resolves");
        block = block_find_by_coords(&ftl_ctx.block_mgr,
                                     ppn.bits.channel, ppn.bits.chip,
                                     ppn.bits.die, ppn.bits.plane,
                                     ppn.bits.block);
        TEST_ASSERT(block != NULL, "dsb-ftl: mapped block exists");
        if (!block) {
            continue;
        }
        TEST_ASSERT(block->dsb_id != 0, "dsb-ftl: write lands on DSB block");
        if (lba == 0) {
            dsb_id = block->dsb_id;
        }
        TEST_ASSERT(block->dsb_id == dsb_id,
                    "dsb-ftl: first row uses one DSB");
        TEST_ASSERT(block->dsb_member < 8,
                    "dsb-ftl: member index stays in target width");
        TEST_ASSERT(ppn.bits.page == 0,
                    "dsb-ftl: first row stays on page zero");
        TEST_ASSERT(!seen[block->dsb_member],
                    "dsb-ftl: member receives one row-zero write");
        seen[block->dsb_member] = true;
    }

    for (u32 i = 0; i < 8; i++) {
        TEST_ASSERT(seen[i], "dsb-ftl: every member was used");
    }

    for (u64 i = 0; i < ftl_ctx.dsb_mgr.group_count; i++) {
        if (ftl_ctx.dsb_mgr.groups[i].id == dsb_id) {
            dsb = &ftl_ctx.dsb_mgr.groups[i];
            break;
        }
    }
    TEST_ASSERT(dsb != NULL, "dsb-ftl: owning DSB can be found");
    if (dsb) {
        TEST_ASSERT(atomic_load(&dsb->valid_pages) == 8,
                    "dsb-ftl: DSB valid counter tracks first row");
        TEST_ASSERT(atomic_load(&dsb->invalid_pages) == 0,
                    "dsb-ftl: DSB invalid counter starts at zero");
    }

    memset(write_data, 0xAB, sizeof(write_data));
    ret = ftl_write(&ftl_ctx, 1, sizeof(write_data), write_data);
    TEST_ASSERT(ret == HFSSS_OK, "dsb-ftl: overwrite succeeds");
    if (dsb) {
        TEST_ASSERT(atomic_load(&dsb->valid_pages) == 7,
                    "dsb-ftl: overwrite invalidates old stream page");
        TEST_ASSERT(atomic_load(&dsb->invalid_pages) == 1,
                    "dsb-ftl: overwrite increments invalid count");
    }
    TEST_ASSERT(ftl_ctx.stream_mgr.streams[FTL_STREAM_HOT].open_dsb != NULL,
                "dsb-ftl: overwrite opens hot stream DSB");

    ret = ftl_trim(&ftl_ctx, 2, sizeof(write_data));
    TEST_ASSERT(ret == HFSSS_OK, "dsb-ftl: trim succeeds");
    if (dsb) {
        TEST_ASSERT(atomic_load(&dsb->valid_pages) == 6,
                    "dsb-ftl: trim decrements valid count");
        TEST_ASSERT(atomic_load(&dsb->invalid_pages) == 2,
                    "dsb-ftl: trim increments invalid count");
    }
    ret = ftl_read(&ftl_ctx, 2, sizeof(read_data), read_data);
    TEST_ASSERT(ret == HFSSS_ERR_NOENT, "dsb-ftl: trimmed LBA is unmapped");

    ftl_cleanup(&ftl_ctx);
    hal_cleanup(&hal_ctx);
    hal_nand_dev_cleanup(&nand_dev);
    media_cleanup(&media_ctx);
}

static void test_ftl_write_rejects_out_of_range_before_dsb_reserve(void)
{
    struct media_config media_config;
    struct media_ctx media_ctx;
    struct hal_nand_dev nand_dev;
    struct hal_ctx hal_ctx;
    struct ftl_ctx ftl_ctx;
    struct ftl_config ftl_config;
    u8 write_data[4096];
    u64 free_before;
    int ret;

    printf("\n=== FTL write range validation before DSB reserve ===\n");

    memset(&media_config, 0, sizeof(media_config));
    media_config.channel_count = 1;
    media_config.chips_per_channel = 1;
    media_config.dies_per_chip = 1;
    media_config.planes_per_die = 1;
    media_config.blocks_per_plane = 8;
    media_config.pages_per_block = 4;
    media_config.page_size = sizeof(write_data);
    media_config.spare_size = 64;
    media_config.nand_type = NAND_TYPE_TLC;

    ret = media_init(&media_ctx, &media_config);
    TEST_ASSERT(ret == HFSSS_OK, "oob-write: media_init succeeds");
    ret = hal_nand_dev_init(&nand_dev, media_config.channel_count,
                            media_config.chips_per_channel,
                            media_config.dies_per_chip,
                            media_config.planes_per_die,
                            media_config.blocks_per_plane,
                            media_config.pages_per_block,
                            media_config.page_size,
                            media_config.spare_size,
                            &media_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "oob-write: hal_nand_dev_init succeeds");
    ret = hal_init(&hal_ctx, &nand_dev);
    TEST_ASSERT(ret == HFSSS_OK, "oob-write: hal_init succeeds");

    memset(&ftl_config, 0, sizeof(ftl_config));
    ftl_config.total_lbas = 4;
    ftl_config.page_size = media_config.page_size;
    ftl_config.pages_per_block = media_config.pages_per_block;
    ftl_config.blocks_per_plane = media_config.blocks_per_plane;
    ftl_config.planes_per_die = media_config.planes_per_die;
    ftl_config.dies_per_chip = media_config.dies_per_chip;
    ftl_config.chips_per_channel = media_config.chips_per_channel;
    ftl_config.channel_count = media_config.channel_count;
    ftl_config.op_ratio = 10;
    ftl_config.gc_policy = GC_POLICY_GREEDY;
    ftl_config.gc_threshold = 1;
    ftl_config.gc_hiwater = 2;
    ftl_config.gc_lowater = 0;

    ret = ftl_init(&ftl_ctx, &ftl_config, &hal_ctx);
    TEST_ASSERT(ret == HFSSS_OK, "oob-write: ftl_init succeeds");
    free_before = block_get_free_count(&ftl_ctx.block_mgr);

    memset(write_data, 0x5A, sizeof(write_data));
    ret = ftl_write(&ftl_ctx, ftl_config.total_lbas,
                    sizeof(write_data), write_data);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL,
                "oob-write: write at total_lbas is rejected");
    TEST_ASSERT(ftl_ctx.host_open_dsb == NULL,
                "oob-write: invalid write does not open a host DSB");
    TEST_ASSERT(block_get_free_count(&ftl_ctx.block_mgr) == free_before,
                "oob-write: invalid write does not reserve blocks");

    ret = ftl_write(&ftl_ctx, ftl_config.total_lbas - 1,
                    sizeof(write_data) * 2, write_data);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL,
                "oob-write: write extending past total_lbas is rejected");
    TEST_ASSERT(ftl_ctx.host_open_dsb == NULL,
                "oob-write: spanning invalid write does not open a host DSB");
    TEST_ASSERT(block_get_free_count(&ftl_ctx.block_mgr) == free_before,
                "oob-write: spanning invalid write does not reserve blocks");

    ftl_cleanup(&ftl_ctx);
    hal_cleanup(&hal_ctx);
    hal_nand_dev_cleanup(&nand_dev);
    media_cleanup(&media_ctx);
}

/* Main */
int main(void)
{
    printf("========================================\n");
    printf("HFSSS FTL Module Tests\n");
    printf("========================================\n");

    int result = 0;

    (void)result; /* Suppress unused variable warning */

    test_mapping();
    test_block_mgr();
    test_gc();
    test_ftl();
    test_block_mark_bad_from_free();
    test_block_state_transition_matrix();
    test_gc_flush_dst_closes_block();
    test_gc_run_relocates_mapping_ctx_pages();
    test_gc_run_without_hal_invalidates_victim_mappings();
    test_gc_run_mt_relocates_taa_pages_without_dsb();
    test_gc_run_mt_relocates_taa_pages_with_dsb();
    test_error_direct_paths();
    test_ecc_direct_paths();
    test_wear_level_direct_paths();
    test_ftl_dsb_write_placement_and_accounting();
    test_ftl_write_rejects_out_of_range_before_dsb_reserve();

    printf("\n========================================\n");
    printf("Test Summary\n");
    printf("========================================\n");
    printf("  Total:  %d\n", tests_run);
    printf("  Passed: %d\n", tests_passed);
    printf("  Failed: %d\n", tests_failed);

    if (tests_failed == 0) {
        printf("\n  [SUCCESS] All tests passed!\n");
        return 0;
    } else {
        printf("\n  [FAILURE] Some tests failed!\n");
        return 1;
    }
}
