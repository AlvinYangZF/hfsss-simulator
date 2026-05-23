#include <stdio.h>
#include <stdatomic.h>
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

static void test_dsb_manager_invalid_inputs_and_low_space(void)
{
    struct ftl_config cfg = make_cfg();
    struct block_mgr blocks;
    struct ftl_dsb_mgr mgr;
    struct block_desc *reserved;
    struct ftl_data_superblock *dsb;
    int rc;

    printf("\n=== data_superblock: invalid inputs and low-space rollback ===\n");

    rc = block_mgr_init(&blocks, 1, 1, 1, 1, 4);
    TEST_ASSERT(rc == HFSSS_OK, "small block_mgr_init succeeds");
    TEST_ASSERT(dsb_mgr_init(NULL, &cfg, &blocks) == HFSSS_ERR_INVAL,
                "dsb_mgr_init rejects NULL manager");
    TEST_ASSERT(dsb_mgr_init(&mgr, NULL, &blocks) == HFSSS_ERR_INVAL,
                "dsb_mgr_init rejects NULL config");
    TEST_ASSERT(dsb_mgr_init(&mgr, &cfg, NULL) == HFSSS_ERR_INVAL,
                "dsb_mgr_init rejects NULL block manager");
    TEST_ASSERT(dsb_mgr_init(&mgr, &cfg, &blocks) == HFSSS_ERR_NOSPC,
                "dsb_mgr_init rejects fewer blocks than min width");
    dsb_mgr_cleanup(NULL);
    block_mgr_cleanup(&blocks);

    rc = block_mgr_init(&blocks, cfg.channel_count, cfg.chips_per_channel,
                        cfg.dies_per_chip, cfg.planes_per_die, 1);
    TEST_ASSERT(rc == HFSSS_OK, "single-block-per-lane block_mgr_init succeeds");
    reserved = block_alloc_for_lane(&blocks, 1, 0, 1, 1);
    TEST_ASSERT(reserved != NULL, "pre-allocate one lane to force DSB rollback");
    rc = dsb_mgr_init(&mgr, &cfg, &blocks);
    TEST_ASSERT(rc == HFSSS_OK, "dsb_mgr_init succeeds for rollback case");
    TEST_ASSERT(dsb_alloc_open(NULL) == NULL, "dsb_alloc_open rejects NULL manager");
    mgr.enabled = false;
    TEST_ASSERT(dsb_alloc_open(&mgr) == NULL, "dsb_alloc_open rejects disabled manager");
    mgr.enabled = true;
    dsb = dsb_alloc_open(&mgr);
    TEST_ASSERT(dsb == NULL, "dsb_alloc_open rolls back below min width");
    TEST_ASSERT(mgr.free_list != NULL, "rolled-back DSB returns to free list");
    TEST_ASSERT(block_get_free_count(&blocks) == 7,
                "rollback restored every DSB-owned block");
    TEST_ASSERT(block_free(&blocks, reserved) == HFSSS_OK,
                "pre-allocated lane block can be returned");
    dsb_mgr_cleanup(&mgr);
    block_mgr_cleanup(&blocks);
}

static void test_dsb_manager_multiple_groups_and_victims(void)
{
    struct ftl_config cfg = make_cfg();
    struct block_mgr blocks;
    struct ftl_dsb_mgr mgr;
    struct ftl_data_superblock *first;
    struct ftl_data_superblock *second;
    struct ftl_data_superblock *victim;
    int rc;

    printf("\n=== data_superblock: victim policies and free-list exhaustion ===\n");

    cfg.blocks_per_plane = 2;
    rc = block_mgr_init(&blocks, cfg.channel_count, cfg.chips_per_channel,
                        cfg.dies_per_chip, cfg.planes_per_die,
                        cfg.blocks_per_plane);
    TEST_ASSERT(rc == HFSSS_OK, "block_mgr_init succeeds");
    rc = dsb_mgr_init(&mgr, &cfg, &blocks);
    TEST_ASSERT(rc == HFSSS_OK, "dsb_mgr_init succeeds");

    first = dsb_alloc_open(&mgr);
    second = dsb_alloc_open(&mgr);
    TEST_ASSERT(first != NULL, "first DSB alloc succeeds");
    TEST_ASSERT(second != NULL, "second DSB alloc succeeds");
    if (first && second) {
        first->last_write_ts = 20;
        second->last_write_ts = 10;
        first->erase_count_min = 2;
        second->erase_count_min = 0;
        atomic_store(&first->valid_pages, 6);
        atomic_store(&first->invalid_pages, 2);
        atomic_store(&second->valid_pages, 2);
        atomic_store(&second->invalid_pages, 6);

        TEST_ASSERT(dsb_close(&mgr, second) == HFSSS_OK, "close second succeeds");
        TEST_ASSERT(dsb_close(&mgr, first) == HFSSS_OK, "close first succeeds");
        TEST_ASSERT(dsb_alloc_open(&mgr) == NULL, "free-list exhaustion returns NULL");

        victim = dsb_find_victim(&mgr, GC_POLICY_GREEDY);
        TEST_ASSERT(victim == second, "greedy victim prefers higher invalid ratio");
        victim = dsb_find_victim(&mgr, GC_POLICY_FIFO);
        TEST_ASSERT(victim == second, "FIFO victim prefers oldest write timestamp");
        victim = dsb_find_victim(&mgr, GC_POLICY_COST_BENEFIT);
        TEST_ASSERT(victim == second, "cost-benefit victim prefers lower score");

        TEST_ASSERT(dsb_free(&mgr, first) == HFSSS_OK,
                    "closed DSB can be freed directly");
        TEST_ASSERT(dsb_free(&mgr, second) == HFSSS_OK,
                    "second closed DSB can be freed directly");
    }
    TEST_ASSERT(dsb_find_victim(NULL, GC_POLICY_GREEDY) == NULL,
                "victim lookup rejects NULL manager");

    dsb_mgr_cleanup(&mgr);
    block_mgr_cleanup(&blocks);
}

static void test_dsb_mark_ppn_invalid_paths(void)
{
    struct ftl_config cfg = make_cfg();
    struct block_mgr blocks;
    struct ftl_dsb_mgr mgr;
    struct ftl_data_superblock *dsb;
    struct ftl_dsb_member *member;
    union ppn ppn;
    int rc;

    printf("\n=== data_superblock: PPN invalidation accounting ===\n");

    rc = block_mgr_init(&blocks, cfg.channel_count, cfg.chips_per_channel,
                        cfg.dies_per_chip, cfg.planes_per_die,
                        cfg.blocks_per_plane);
    TEST_ASSERT(rc == HFSSS_OK, "block_mgr_init succeeds");
    rc = dsb_mgr_init(&mgr, &cfg, &blocks);
    TEST_ASSERT(rc == HFSSS_OK, "dsb_mgr_init succeeds");
    dsb = dsb_alloc_open(&mgr);
    TEST_ASSERT(dsb != NULL, "dsb_alloc_open returns a group");

    ppn.raw = 0;
    ppn.bits.channel = 1;
    ppn.bits.chip = 0;
    ppn.bits.die = 1;
    ppn.bits.plane = 1;
    ppn.bits.block = cfg.blocks_per_plane + 1;
    TEST_ASSERT(dsb_mark_ppn_invalid(NULL, ppn) == HFSSS_ERR_INVAL,
                "mark invalid rejects NULL manager");
    TEST_ASSERT(dsb_mark_ppn_invalid(&mgr, ppn) == HFSSS_ERR_NOENT,
                "mark invalid rejects unknown block");

    if (dsb) {
        member = &dsb->members[0];
        ppn.raw = 0;
        ppn.bits.channel = member->channel;
        ppn.bits.chip = member->chip;
        ppn.bits.die = member->die;
        ppn.bits.plane = member->plane;
        ppn.bits.block = member->block->block_id;
        ppn.bits.page = 0;
        atomic_store(&dsb->valid_pages, 1);
        atomic_store(&dsb->invalid_pages, 0);
        TEST_ASSERT(dsb_mark_ppn_invalid(&mgr, ppn) == HFSSS_OK,
                    "mark invalid succeeds for DSB-owned block");
        TEST_ASSERT(atomic_load(&dsb->valid_pages) == 0,
                    "valid page counter decrements");
        TEST_ASSERT(atomic_load(&dsb->invalid_pages) == 1,
                    "invalid page counter increments");
        member->block->dsb_id = 9999;
        TEST_ASSERT(dsb_mark_ppn_invalid(&mgr, ppn) == HFSSS_ERR_NOENT,
                    "mark invalid rejects stale DSB owner id");
        member->block->dsb_id = dsb->id;
        TEST_ASSERT(dsb_free(&mgr, dsb) == HFSSS_OK,
                    "open DSB can be freed after invalidation");
        TEST_ASSERT(dsb_mark_ppn_invalid(&mgr, ppn) == HFSSS_ERR_NOENT,
                    "mark invalid rejects block without DSB owner");
    }

    dsb_mgr_cleanup(&mgr);
    block_mgr_cleanup(&blocks);
}

static void test_dsb_write_cursor_stripes_across_members(void)
{
    struct ftl_config cfg = make_cfg();
    struct block_mgr blocks;
    struct ftl_dsb_mgr mgr;
    struct ftl_data_superblock *open = NULL;
    struct ftl_dsb_write_target target;
    bool seen[FTL_DSB_MAX_MEMBERS] = { false };
    u64 dsb_id = 0;
    int rc;

    printf("\n=== data_superblock: write cursor striping ===\n");

    rc = block_mgr_init(&blocks, cfg.channel_count, cfg.chips_per_channel,
                        cfg.dies_per_chip, cfg.planes_per_die,
                        cfg.blocks_per_plane);
    TEST_ASSERT(rc == HFSSS_OK, "block_mgr_init succeeds");
    rc = dsb_mgr_init(&mgr, &cfg, &blocks);
    TEST_ASSERT(rc == HFSSS_OK, "dsb_mgr_init succeeds");

    TEST_ASSERT(dsb_reserve_write(NULL, &open, &target) == HFSSS_ERR_INVAL,
                "reserve rejects NULL manager");
    TEST_ASSERT(dsb_reserve_write(&mgr, NULL, &target) == HFSSS_ERR_INVAL,
                "reserve rejects NULL open slot");
    TEST_ASSERT(dsb_reserve_write(&mgr, &open, NULL) == HFSSS_ERR_INVAL,
                "reserve rejects NULL target");

    for (u32 i = 0; i < 8; i++) {
        memset(&target, 0, sizeof(target));
        TEST_ASSERT(dsb_reserve_write(&mgr, &open, &target) == HFSSS_OK,
                    "reserve returns a write target");
        TEST_ASSERT(open != NULL, "reserve opens a host DSB");
        TEST_ASSERT(target.dsb == open, "target belongs to open DSB");
        TEST_ASSERT(target.block != NULL, "target has an allocated block");
        TEST_ASSERT(target.member_index == i, "cursor walks each member");
        TEST_ASSERT(target.ppn.bits.page == 0, "first row stays on page zero");
        if (i == 0) {
            dsb_id = target.dsb->id;
        }
        TEST_ASSERT(target.dsb->id == dsb_id, "first row shares one DSB");
        TEST_ASSERT(target.block->dsb_id == dsb_id, "target block records DSB id");
        seen[target.member_index] = true;
        TEST_ASSERT(dsb_commit_write(&mgr, &open, &target) == HFSSS_OK,
                    "commit records write target");
    }

    for (u32 i = 0; i < 8; i++) {
        TEST_ASSERT(seen[i], "each DSB member receives one row-zero write");
    }
    TEST_ASSERT(open != NULL, "DSB remains open after one full row");
    TEST_ASSERT(atomic_load(&open->valid_pages) == 8,
                "commit increments DSB valid counter");
    TEST_ASSERT(atomic_load(&open->members[0].block->valid_page_count) == 1,
                "commit increments member block valid counter");

    memset(&target, 0, sizeof(target));
    TEST_ASSERT(dsb_reserve_write(&mgr, &open, &target) == HFSSS_OK,
                "reserve advances to next row");
    TEST_ASSERT(target.member_index == 0, "next row restarts at member zero");
    TEST_ASSERT(target.ppn.bits.page == 1, "next row advances page index");
    TEST_ASSERT(dsb_commit_write(&mgr, &open, &target) == HFSSS_OK,
                "commit on next row succeeds");
    TEST_ASSERT(atomic_load(&open->valid_pages) == 9,
                "DSB valid counter includes next-row write");

    TEST_ASSERT(dsb_commit_write(NULL, &open, &target) == HFSSS_ERR_INVAL,
                "commit rejects NULL manager");
    TEST_ASSERT(dsb_commit_write(&mgr, NULL, &target) == HFSSS_ERR_INVAL,
                "commit rejects NULL open slot");
    TEST_ASSERT(dsb_commit_write(&mgr, &open, NULL) == HFSSS_ERR_INVAL,
                "commit rejects NULL target");

    if (open) {
        TEST_ASSERT(dsb_free(&mgr, open) == HFSSS_OK,
                    "open DSB can be freed after cursor test");
    }
    dsb_mgr_cleanup(&mgr);
    block_mgr_cleanup(&blocks);
}

static void test_dsb_pending_write_hides_full_group_from_gc(void)
{
    struct ftl_config cfg = make_cfg();
    struct block_mgr blocks;
    struct ftl_dsb_mgr mgr;
    struct ftl_data_superblock *open = NULL;
    struct ftl_data_superblock *full = NULL;
    struct ftl_dsb_write_target targets[FTL_DSB_MAX_MEMBERS];
    struct ftl_dsb_write_target next;
    int rc;

    printf("\n=== data_superblock: pending full group is not a GC victim ===\n");

    cfg.pages_per_block = 1;
    cfg.blocks_per_plane = 2;
    rc = block_mgr_init(&blocks, cfg.channel_count, cfg.chips_per_channel,
                        cfg.dies_per_chip, cfg.planes_per_die,
                        cfg.blocks_per_plane);
    TEST_ASSERT(rc == HFSSS_OK, "pending-full: block_mgr_init succeeds");
    rc = dsb_mgr_init(&mgr, &cfg, &blocks);
    TEST_ASSERT(rc == HFSSS_OK, "pending-full: dsb_mgr_init succeeds");

    for (u32 i = 0; i < mgr.target_width; i++) {
        memset(&targets[i], 0, sizeof(targets[i]));
        TEST_ASSERT(dsb_reserve_write(&mgr, &open, &targets[i]) == HFSSS_OK,
                    "pending-full: reserve succeeds");
        TEST_ASSERT(dsb_account_write(&mgr, &targets[i]) == HFSSS_OK,
                    "pending-full: account succeeds before publish");
        if (i + 1 < mgr.target_width) {
            TEST_ASSERT(dsb_publish_write(&mgr, &open, &targets[i]) == HFSSS_OK,
                        "pending-full: publish non-final write succeeds");
        } else {
            full = targets[i].dsb;
        }
    }

    TEST_ASSERT(full != NULL, "pending-full: captured full DSB");
    if (full) {
        TEST_ASSERT(atomic_load(&full->pending_writes) == 1,
                    "pending-full: final write remains pending");
        TEST_ASSERT(full->seal_requested == true,
                    "pending-full: full DSB is sealed but not closed");
        TEST_ASSERT(full->state == FTL_DSB_OPEN,
                    "pending-full: pending DSB stays OPEN");
        TEST_ASSERT(dsb_find_victim(&mgr, GC_POLICY_GREEDY) != full,
                    "pending-full: pending DSB is not a GC victim");
    }

    memset(&next, 0, sizeof(next));
    TEST_ASSERT(dsb_reserve_write(&mgr, &open, &next) == HFSSS_OK,
                "pending-full: reserve opens a replacement DSB");
    TEST_ASSERT(full && next.dsb != full,
                "pending-full: replacement reserve does not reuse sealing DSB");
    TEST_ASSERT(dsb_account_write(&mgr, &next) == HFSSS_OK,
                "pending-full: replacement account succeeds");
    TEST_ASSERT(dsb_publish_write(&mgr, &open, &next) == HFSSS_OK,
                "pending-full: replacement publish succeeds");

    if (full) {
        TEST_ASSERT(dsb_publish_write(&mgr, &open,
                                      &targets[mgr.target_width - 1]) == HFSSS_OK,
                    "pending-full: publishing final write succeeds");
        TEST_ASSERT(atomic_load(&full->pending_writes) == 0,
                    "pending-full: final publish clears pending");
        TEST_ASSERT(full->state == FTL_DSB_CLOSED,
                    "pending-full: sealed DSB closes after pending drains");
        TEST_ASSERT(dsb_find_victim(&mgr, GC_POLICY_GREEDY) == full,
                    "pending-full: drained DSB becomes a GC victim");
        TEST_ASSERT(dsb_free(&mgr, full) == HFSSS_OK,
                    "pending-full: free full DSB succeeds");
    }
    if (next.dsb && next.dsb->state != FTL_DSB_FREE) {
        TEST_ASSERT(dsb_free(&mgr, next.dsb) == HFSSS_OK,
                    "pending-full: free replacement DSB succeeds");
    }

    dsb_mgr_cleanup(&mgr);
    block_mgr_cleanup(&blocks);
}

static void test_dsb_cancel_write_drains_pending_without_leaks(void)
{
    struct ftl_config cfg = make_cfg();
    struct block_mgr blocks;
    struct ftl_dsb_mgr mgr;
    struct ftl_data_superblock *open = NULL;
    struct ftl_dsb_write_target target;
    struct ftl_data_superblock *dsb;
    int rc;

    printf("\n=== data_superblock: cancel drains pending reservations ===\n");

    rc = block_mgr_init(&blocks, cfg.channel_count, cfg.chips_per_channel,
                        cfg.dies_per_chip, cfg.planes_per_die,
                        cfg.blocks_per_plane);
    TEST_ASSERT(rc == HFSSS_OK, "cancel-pending: block_mgr_init succeeds");
    rc = dsb_mgr_init(&mgr, &cfg, &blocks);
    TEST_ASSERT(rc == HFSSS_OK, "cancel-pending: dsb_mgr_init succeeds");

    memset(&target, 0, sizeof(target));
    TEST_ASSERT(dsb_reserve_write(&mgr, &open, &target) == HFSSS_OK,
                "cancel-pending: reserve succeeds");
    dsb = target.dsb;
    TEST_ASSERT(dsb != NULL, "cancel-pending: captured reserved DSB");
    TEST_ASSERT(dsb && atomic_load(&dsb->pending_writes) == 1,
                "cancel-pending: reserve increments pending");
    TEST_ASSERT(dsb_cancel_write(&mgr, &open, &target) == HFSSS_OK,
                "cancel-pending: unprogrammed cancel succeeds");
    TEST_ASSERT(open == NULL, "cancel-pending: cancel clears open pointer");
    TEST_ASSERT(dsb && atomic_load(&dsb->pending_writes) == 0,
                "cancel-pending: cancel clears pending");
    TEST_ASSERT(dsb && dsb->state == FTL_DSB_FREE,
                "cancel-pending: empty canceled DSB returns to free list");

    memset(&target, 0, sizeof(target));
    TEST_ASSERT(dsb_reserve_write(&mgr, &open, &target) == HFSSS_OK,
                "cancel-pending: programmed reserve succeeds");
    dsb = target.dsb;
    TEST_ASSERT(dsb_account_write(&mgr, &target) == HFSSS_OK,
                "cancel-pending: account succeeds");
    TEST_ASSERT(dsb_cancel_write(&mgr, &open, &target) == HFSSS_OK,
                "cancel-pending: programmed cancel succeeds");
    TEST_ASSERT(dsb && atomic_load(&dsb->pending_writes) == 0,
                "cancel-pending: programmed cancel clears pending");
    TEST_ASSERT(dsb && atomic_load(&dsb->valid_pages) == 0,
                "cancel-pending: programmed cancel removes valid page");
    TEST_ASSERT(dsb && atomic_load(&dsb->invalid_pages) == 1,
                "cancel-pending: programmed cancel records invalid page");
    TEST_ASSERT(dsb && dsb->state == FTL_DSB_OPEN,
                "cancel-pending: programmed cancel keeps reusable DSB open");
    TEST_ASSERT(open == dsb,
                "cancel-pending: programmed cancel preserves open pointer");
    TEST_ASSERT(dsb_find_victim(&mgr, GC_POLICY_GREEDY) != dsb,
                "cancel-pending: reusable DSB is not a victim yet");
    TEST_ASSERT(dsb && dsb_free(&mgr, dsb) == HFSSS_OK,
                "cancel-pending: free programmed canceled DSB succeeds");

    TEST_ASSERT(dsb_cancel_write(NULL, &open, &target) == HFSSS_ERR_INVAL,
                "cancel-pending: cancel rejects NULL manager");
    TEST_ASSERT(dsb_cancel_write(&mgr, NULL, &target) == HFSSS_ERR_INVAL,
                "cancel-pending: cancel rejects NULL open slot");
    TEST_ASSERT(dsb_cancel_write(&mgr, &open, NULL) == HFSSS_ERR_INVAL,
                "cancel-pending: cancel rejects NULL target");

    dsb_mgr_cleanup(&mgr);
    block_mgr_cleanup(&blocks);
}

static void test_dsb_state_machine_edges(void)
{
    struct ftl_config cfg = make_cfg();
    struct block_mgr blocks;
    struct ftl_dsb_mgr mgr;
    struct ftl_data_superblock *open = NULL;
    struct ftl_data_superblock *dsb;
    struct ftl_dsb_write_target target;
    int rc;

    printf("\n=== data_superblock: state machine edge cases ===\n");

    rc = block_mgr_init(&blocks, cfg.channel_count, cfg.chips_per_channel,
                        cfg.dies_per_chip, cfg.planes_per_die,
                        cfg.blocks_per_plane);
    TEST_ASSERT(rc == HFSSS_OK, "block_mgr_init succeeds");
    rc = dsb_mgr_init(&mgr, &cfg, &blocks);
    TEST_ASSERT(rc == HFSSS_OK, "dsb_mgr_init succeeds");

    dsb = dsb_alloc_open(&mgr);
    TEST_ASSERT(dsb != NULL, "dsb_alloc_open returns an edge-test group");
    if (!dsb) {
        dsb_mgr_cleanup(&mgr);
        block_mgr_cleanup(&blocks);
        return;
    }

    TEST_ASSERT(dsb_mark_gc(&mgr, dsb) == HFSSS_ERR_INVAL,
                "mark GC rejects an OPEN DSB");
    TEST_ASSERT(dsb_close(&mgr, dsb) == HFSSS_OK, "close succeeds");
    TEST_ASSERT(dsb_close(&mgr, dsb) == HFSSS_OK,
                "close is idempotent for CLOSED DSB");
    TEST_ASSERT(dsb_mark_gc(&mgr, dsb) == HFSSS_OK, "mark GC succeeds");
    TEST_ASSERT(dsb_mark_gc(&mgr, dsb) == HFSSS_OK,
                "mark GC is idempotent for GC DSB");
    TEST_ASSERT(dsb_close(&mgr, dsb) == HFSSS_ERR_INVAL,
                "close rejects a GC DSB");
    TEST_ASSERT(dsb_unmark_gc(&mgr, dsb) == HFSSS_OK, "unmark GC succeeds");
    TEST_ASSERT(dsb_unmark_gc(&mgr, dsb) == HFSSS_OK,
                "unmark GC is idempotent for CLOSED DSB");
    TEST_ASSERT(dsb_free(&mgr, dsb) == HFSSS_OK, "free closed DSB succeeds");
    TEST_ASSERT(dsb_free(&mgr, dsb) == HFSSS_ERR_INVAL,
                "free rejects an already FREE DSB");
    TEST_ASSERT(dsb_unmark_gc(&mgr, dsb) == HFSSS_ERR_INVAL,
                "unmark GC rejects a FREE DSB");

    memset(&target, 0, sizeof(target));
    TEST_ASSERT(dsb_abort_write(NULL, &open, &target) == HFSSS_ERR_INVAL,
                "abort rejects NULL manager");
    TEST_ASSERT(dsb_abort_write(&mgr, NULL, &target) == HFSSS_ERR_INVAL,
                "abort rejects NULL open slot");
    TEST_ASSERT(dsb_abort_write(&mgr, &open, NULL) == HFSSS_ERR_INVAL,
                "abort rejects NULL target");

    memset(&target, 0, sizeof(target));
    TEST_ASSERT(dsb_reserve_write(&mgr, &open, &target) == HFSSS_OK,
                "reserve for empty abort succeeds");
    TEST_ASSERT(block_mark_bad(&blocks, target.block) == HFSSS_OK,
                "mark reserved target block bad");
    TEST_ASSERT(dsb_abort_write(&mgr, &open, &target) == HFSSS_OK,
                "abort frees an empty DSB after bad member deactivation");
    TEST_ASSERT(open == NULL, "abort clears the caller's open DSB");
    TEST_ASSERT(target.dsb->state == FTL_DSB_FREE,
                "empty aborted DSB returns to FREE");

    memset(&target, 0, sizeof(target));
    TEST_ASSERT(dsb_reserve_write(&mgr, &open, &target) == HFSSS_OK,
                "reserve for live abort succeeds");
    atomic_store(&target.dsb->valid_pages, 1);
    TEST_ASSERT(dsb_close(&mgr, target.dsb) == HFSSS_OK,
                "close live DSB before abort succeeds");
    TEST_ASSERT(dsb_abort_write(&mgr, &open, &target) == HFSSS_OK,
                "abort leaves a live CLOSED DSB in place");
    TEST_ASSERT(target.dsb->state == FTL_DSB_CLOSED,
                "live aborted DSB remains CLOSED");
    TEST_ASSERT(dsb_free(&mgr, target.dsb) == HFSSS_OK,
                "free live-abort DSB succeeds");

    dsb = dsb_alloc_open(&mgr);
    TEST_ASSERT(dsb != NULL, "dsb_alloc_open returns bad-member free group");
    if (dsb) {
        TEST_ASSERT(block_mark_bad(&blocks, dsb->members[0].block) == HFSSS_OK,
                    "mark one member bad before DSB free");
        TEST_ASSERT(dsb_free(&mgr, dsb) == HFSSS_OK,
                    "free skips bad member instead of returning it to free list");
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
    test_dsb_manager_invalid_inputs_and_low_space();
    test_dsb_manager_multiple_groups_and_victims();
    test_dsb_mark_ppn_invalid_paths();
    test_dsb_write_cursor_stripes_across_members();
    test_dsb_pending_write_hides_full_group_from_gc();
    test_dsb_cancel_write_drains_pending_without_leaks();
    test_dsb_state_machine_edges();

    printf("\n========================================\n");
    printf("Tests run: %d, Passed: %d, Failed: %d\n",
           tests_run, tests_passed, tests_failed);
    printf("========================================\n");

    return tests_failed == 0 ? 0 : 1;
}
