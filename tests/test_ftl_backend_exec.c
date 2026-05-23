#include <stdio.h>
#include <string.h>

#include "ftl/ftl_backend_exec.h"
#include "ftl/ftl.h"
#include "hal/hal.h"
#include "media/media.h"

static int total = 0, passed = 0, failed = 0;

#define TEST_ASSERT(cond, msg) do { \
    total++; \
    if (cond) { printf("  [PASS] %s\n", msg); passed++; } \
    else      { printf("  [FAIL] %s\n", msg); failed++; } \
} while (0)

static void make_config(struct media_config *mcfg, struct ftl_config *fcfg)
{
    memset(mcfg, 0, sizeof(*mcfg));
    mcfg->channel_count = 2;
    mcfg->chips_per_channel = 1;
    mcfg->dies_per_chip = 1;
    mcfg->planes_per_die = 1;
    mcfg->blocks_per_plane = 8;
    mcfg->pages_per_block = 8;
    mcfg->page_size = 4096;
    mcfg->spare_size = 64;
    mcfg->nand_type = NAND_TYPE_TLC;

    memset(fcfg, 0, sizeof(*fcfg));
    fcfg->channel_count = mcfg->channel_count;
    fcfg->chips_per_channel = mcfg->chips_per_channel;
    fcfg->dies_per_chip = mcfg->dies_per_chip;
    fcfg->planes_per_die = mcfg->planes_per_die;
    fcfg->blocks_per_plane = mcfg->blocks_per_plane;
    fcfg->pages_per_block = mcfg->pages_per_block;
    fcfg->page_size = mcfg->page_size;
    fcfg->total_lbas = 256;
    fcfg->op_ratio = 20;
    fcfg->gc_policy = GC_POLICY_GREEDY;
}

static void test_backend_exec_program_read(void)
{
    printf("\n=== ftl_backend_exec program/read ===\n");

    struct media_ctx media;
    struct hal_nand_dev nand;
    struct hal_ctx hal;
    struct ftl_ctx ftl;
    struct media_config mcfg;
    struct ftl_config fcfg;
    union ppn ppn;
    uint8_t wbuf[4096];
    uint8_t rbuf[4096];
    int ret;

    make_config(&mcfg, &fcfg);
    TEST_ASSERT(media_init(&media, &mcfg) == HFSSS_OK, "media init succeeds");
    TEST_ASSERT(hal_nand_dev_init(&nand, 2, 1, 1, 1, 8, 8, 4096, 64, &media) == HFSSS_OK,
                "hal nand init succeeds");
    TEST_ASSERT(hal_init(&hal, &nand) == HFSSS_OK, "hal init succeeds");
    TEST_ASSERT(ftl_init(&ftl, &fcfg, &hal) == HFSSS_OK, "ftl init succeeds");

    ppn.raw = 0;
    ppn.bits.channel = 1;
    ppn.bits.block = 0;
    ppn.bits.page = 0;

    memset(wbuf, 0x5A, sizeof(wbuf));
    memset(rbuf, 0, sizeof(rbuf));
    ret = ftl_backend_submit_program(&ftl, ppn, wbuf, NULL,
                                     FTL_BACKEND_HOST_WRITE);
    TEST_ASSERT(ret == HFSSS_OK, "program through backend succeeds");
    ret = ftl_backend_submit_read(&ftl, ppn, rbuf, NULL,
                                  FTL_BACKEND_HOST_READ);
    TEST_ASSERT(ret == HFSSS_OK, "read through backend succeeds");
    TEST_ASSERT(memcmp(wbuf, rbuf, sizeof(wbuf)) == 0,
                "backend read data matches program data");

    ppn.bits.channel = 7;
    ret = ftl_backend_submit_read(&ftl, ppn, rbuf, NULL,
                                  FTL_BACKEND_HOST_READ);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL, "invalid channel is rejected");

    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);
    media_cleanup(&media);
}

int main(void)
{
    printf("FTL backend execution tests\n");
    printf("===========================\n");

    test_backend_exec_program_read();

    printf("\n========================================\n");
    printf("Tests run: %d, Passed: %d, Failed: %d\n", total, passed, failed);
    printf("========================================\n");

    return failed == 0 ? 0 : 1;
}
