#include "ftl/ftl_dump.h"
#include "ftl/ftl.h"
#include "hal/hal.h"
#include "media/media.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    fcfg->total_lbas = 128;
    fcfg->op_ratio = 20;
    fcfg->gc_policy = GC_POLICY_GREEDY;
}

static void test_live_dump_contains_write_and_trim_state(void)
{
    struct media_ctx media;
    struct hal_nand_dev nand;
    struct hal_ctx hal;
    struct ftl_ctx ftl;
    struct media_config mcfg;
    struct ftl_config fcfg;
    struct ftl_dump_buffer buf;
    struct ftl_dump_rebuild_ctx rebuild;
    union ppn ppn;
    u8 data[4096];

    make_config(&mcfg, &fcfg);
    memset(&buf, 0, sizeof(buf));
    memset(&rebuild, 0, sizeof(rebuild));
    memset(data, 0x5a, sizeof(data));

    assert(media_init(&media, &mcfg) == HFSSS_OK);
    assert(hal_nand_dev_init(&nand, 2, 1, 1, 1, 8, 8, 4096, 64, &media) == HFSSS_OK);
    assert(hal_init(&hal, &nand) == HFSSS_OK);
    assert(ftl_init(&ftl, &fcfg, &hal) == HFSSS_OK);

    assert(ftl_write(&ftl, 10, sizeof(data), data) == HFSSS_OK);
    assert(ftl_write(&ftl, 11, sizeof(data), data) == HFSSS_OK);
    assert(ftl_trim(&ftl, 11, sizeof(data)) == HFSSS_OK);

    assert(ftl_dump_live_to_buffer(&ftl, FTL_DUMP_INCLUDE_L2P |
                                         FTL_DUMP_INCLUDE_TRIM,
                                   &buf) == HFSSS_OK);
    if (getenv("HFSSS_FTL_DUMP_OUT")) {
        FILE *f = fopen(getenv("HFSSS_FTL_DUMP_OUT"), "wb");
        assert(f != NULL);
        assert(fwrite(buf.data, 1, (size_t)buf.len, f) == (size_t)buf.len);
        fclose(f);
    }
    assert(ftl_dump_rebuild_from_buffer(&rebuild, buf.data, buf.len) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 10, &ppn) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 11, &ppn) == HFSSS_ERR_NOENT);

    ftl_dump_rebuild_cleanup(&rebuild);
    ftl_dump_buffer_cleanup(&buf);
    ftl_cleanup(&ftl);
    hal_cleanup(&hal);
    hal_nand_dev_cleanup(&nand);
    media_cleanup(&media);
}

int main(void)
{
    test_live_dump_contains_write_and_trim_state();
    return 0;
}
