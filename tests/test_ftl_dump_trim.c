#include "ftl/ftl_dump.h"

#include <assert.h>
#include <string.h>

static void test_trim_bitmap_clears_only_at_bitmap_epoch(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_trim_bitmap_header hdr;
    u64 bitmap_words[1];
    union ppn ppn;

    memset(&rebuild, 0, sizeof(rebuild));
    memset(&hdr, 0, sizeof(hdr));
    bitmap_words[0] = 1ULL << 4;
    hdr.base_lba = 0;
    hdr.lba_count = 64;
    hdr.bitmap_epoch = 100;
    hdr.bit_count = 64;
    hdr.word_bits = 64;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 4, 0x444, 90) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_trim_bitmap(&rebuild, &hdr, bitmap_words, 1) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 4, &ppn) == HFSSS_ERR_NOENT);

    assert(ftl_dump_rebuild_force_set(&rebuild, 4, 0x445, 101) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_trim_bitmap(&rebuild, &hdr, bitmap_words, 1) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 4, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x445);
    ftl_dump_rebuild_cleanup(&rebuild);
}

static void test_trim_range_sequence_vs_write_sequence(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_trim_range_record tr;
    union ppn ppn;

    memset(&rebuild, 0, sizeof(rebuild));
    memset(&tr, 0, sizeof(tr));
    tr.start_lba = 10;
    tr.length = 8;
    tr.sequence = 200;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 12, 0x1200, 199) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 13, 0x1300, 201) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_trim_ranges(&rebuild, &tr, 1) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 12, &ppn) == HFSSS_ERR_NOENT);
    assert(ftl_dump_rebuild_lookup(&rebuild, 13, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x1300);
    ftl_dump_rebuild_cleanup(&rebuild);
}

int main(void)
{
    test_trim_bitmap_clears_only_at_bitmap_epoch();
    test_trim_range_sequence_vs_write_sequence();
    return 0;
}
