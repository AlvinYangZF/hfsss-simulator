#include "ftl/ftl_dump.h"

#include <assert.h>
#include <string.h>

static void test_flat_l2p_dump_round_trip(void)
{
    struct ftl_dump_l2p_record records[2];
    struct ftl_dump_rebuild_ctx rebuild;
    union ppn ppn;

    memset(records, 0, sizeof(records));
    memset(&rebuild, 0, sizeof(rebuild));
    records[0].lba = 5;
    records[0].ppn_raw = 0x100;
    records[0].sequence = 10;
    records[1].lba = 7;
    records[1].ppn_raw = 0x200;
    records[1].sequence = 11;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_l2p_records(&rebuild, records, 2) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 5, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x100);
    assert(ftl_dump_rebuild_lookup(&rebuild, 7, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x200);
    ftl_dump_rebuild_cleanup(&rebuild);
}

int main(void)
{
    test_flat_l2p_dump_round_trip();
    return 0;
}
