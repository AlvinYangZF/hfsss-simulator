#include <stdio.h>
#include <string.h>

#include "common/common.h"
#include "ftl/block.h"
#include "ftl/data_superblock.h"
#include "ftl/ftl.h"
#include "ftl/gc.h"

static int tests_run;
static int tests_passed;
static int tests_failed;

#define TEST_ASSERT(cond, msg)                          \
    do {                                                \
        tests_run++;                                    \
        if (cond) {                                     \
            tests_passed++;                             \
            printf("  [PASS] %s\n", msg);              \
        } else {                                        \
            tests_failed++;                             \
            printf("  [FAIL] %s\n", msg);              \
        }                                               \
    } while (0)

static struct ftl_config make_cfg(void)
{
    struct ftl_config cfg;

    memset(&cfg, 0, sizeof(cfg));
    cfg.total_lbas = 512;
    cfg.page_size = 4096;
    cfg.pages_per_block = 8;
    cfg.blocks_per_plane = 4;
    cfg.planes_per_die = 2;
    cfg.dies_per_chip = 2;
    cfg.chips_per_channel = 1;
    cfg.channel_count = 2;
    cfg.op_ratio = 20;
    cfg.gc_policy = GC_POLICY_GREEDY;
    cfg.gc_threshold = 2;
    cfg.gc_hiwater = 4;
    cfg.gc_lowater = 1;
    return cfg;
}

static void test_block_alloc_for_lane(void)
{
    struct block_mgr blocks;
    struct block_desc *block;
    int rc;

    printf("\n=== data_superblock: full-lane block allocation ===\n");

    rc = block_mgr_init(&blocks, 2, 1, 2, 2, 4);
    TEST_ASSERT(rc == HFSSS_OK, "block_mgr_init succeeds");

    block = block_alloc_for_lane(&blocks, 1, 0, 1, 0);
    TEST_ASSERT(block != NULL, "lane allocation returns a block");
    if (block) {
        TEST_ASSERT(block->channel == 1, "allocated block channel matches lane");
        TEST_ASSERT(block->chip == 0, "allocated block chip matches lane");
        TEST_ASSERT(block->die == 1, "allocated block die matches lane");
        TEST_ASSERT(block->plane == 0, "allocated block plane matches lane");
        TEST_ASSERT(block->state == FTL_BLOCK_OPEN, "allocated block is OPEN");
        TEST_ASSERT(block->dsb_id == 0, "newly allocated block has no DSB owner");
        TEST_ASSERT(block->dsb_member == 0, "newly allocated block owner member is zero");
    }

    block_mgr_cleanup(&blocks);
}

static void test_dsb_manager_allocates_and_transitions_group(void)
{
    struct ftl_config cfg = make_cfg();
    struct block_mgr blocks;
    struct ftl_dsb_mgr mgr;
    struct ftl_data_superblock *dsb;
    int rc;

    printf("\n=== data_superblock: manager allocation and transitions ===\n");

    rc = block_mgr_init(&blocks, cfg.channel_count, cfg.chips_per_channel,
                        cfg.dies_per_chip, cfg.planes_per_die,
                        cfg.blocks_per_plane);
    TEST_ASSERT(rc == HFSSS_OK, "block_mgr_init succeeds");

    rc = dsb_mgr_init(&mgr, &cfg, &blocks);
    TEST_ASSERT(rc == HFSSS_OK, "dsb_mgr_init succeeds");
    TEST_ASSERT(mgr.enabled == true, "DSB manager enabled by default");
    TEST_ASSERT(mgr.target_width == 8, "target width follows lane count");
    TEST_ASSERT(mgr.min_width == 8, "min width follows small-device lane count");

    dsb = dsb_alloc_open(&mgr);
    TEST_ASSERT(dsb != NULL, "dsb_alloc_open returns a group");
    if (dsb) {
        TEST_ASSERT(dsb->id != 0, "allocated DSB has non-zero id");
        TEST_ASSERT(dsb->state == FTL_DSB_OPEN, "allocated DSB is OPEN");
        TEST_ASSERT(dsb->member_count == 8, "DSB has one member per lane");
        TEST_ASSERT(dsb->data_member_count == 8, "all initial members are data members");
        TEST_ASSERT(dsb->pages_per_member == cfg.pages_per_block,
                    "pages_per_member follows geometry");
        TEST_ASSERT(dsb->members[0].block != NULL, "first member has a block");
        TEST_ASSERT(dsb->members[0].block->dsb_id == dsb->id,
                    "member block records DSB id");
        TEST_ASSERT(dsb->members[0].block->dsb_member == 0,
                    "member block records member index");

        TEST_ASSERT(dsb_close(&mgr, dsb) == HFSSS_OK, "close succeeds");
        TEST_ASSERT(dsb->state == FTL_DSB_CLOSED, "closed DSB state is CLOSED");
        TEST_ASSERT(dsb_find_victim(&mgr, GC_POLICY_GREEDY) == dsb,
                    "closed DSB can be selected as victim");
        TEST_ASSERT(dsb_mark_gc(&mgr, dsb) == HFSSS_OK, "mark GC succeeds");
        TEST_ASSERT(dsb->state == FTL_DSB_GC, "GC DSB state is GC");
        TEST_ASSERT(dsb_free(&mgr, dsb) == HFSSS_OK, "free succeeds");
        TEST_ASSERT(dsb->state == FTL_DSB_FREE, "freed DSB returns to FREE");
        TEST_ASSERT(dsb->member_count == 0, "freed DSB drops members");
    }

    dsb_mgr_cleanup(&mgr);
    block_mgr_cleanup(&blocks);
}

int main(void)
{
    printf("Data superblock tests\n");
    printf("=====================\n");

    test_block_alloc_for_lane();
    test_dsb_manager_allocates_and_transitions_group();

    printf("\n========================================\n");
    printf("Tests run: %d, Passed: %d, Failed: %d\n",
           tests_run, tests_passed, tests_failed);
    printf("========================================\n");

    return tests_failed == 0 ? 0 : 1;
}
