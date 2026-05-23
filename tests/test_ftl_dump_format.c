#include "ftl/ftl_dump.h"
#include "common/common.h"

#include <assert.h>
#include <string.h>

static void test_header_init_sets_magic_and_version(void)
{
    struct ftl_dump_file_header hdr;
    memset(&hdr, 0, sizeof(hdr));

    assert(ftl_dump_header_init(&hdr, 1024, 4096, 123) == HFSSS_OK);
    assert(hdr.magic == FTL_DUMP_MAGIC);
    assert(hdr.version == FTL_DUMP_VERSION);
    assert(hdr.total_lbas == 1024);
    assert(hdr.page_size == 4096);
    assert(hdr.snapshot_sequence == 123);
}

int main(void)
{
    test_header_init_sets_magic_and_version();
    return 0;
}
