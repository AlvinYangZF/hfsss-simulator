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

static void test_section_round_trip_validates_crc(void)
{
    struct ftl_dump_section_header sh;
    const char payload[] = "mapping-section";
    u8 out[256];
    u64 written = 0;

    assert(ftl_dump_write_section_to_mem(out, sizeof(out),
           FTL_DUMP_SECTION_SUMMARY, payload, sizeof(payload),
           10, 20, &sh, &written) == HFSSS_OK);
    assert(sh.type == FTL_DUMP_SECTION_SUMMARY);
    assert(sh.record_count == 1);
    assert(sh.base_sequence == 10);
    assert(sh.end_sequence == 20);
    assert(written == sizeof(sh) + sizeof(payload));
    assert(ftl_dump_validate_section(out, written, &sh) == HFSSS_OK);

    out[sizeof(sh)] ^= 0x1;
    assert(ftl_dump_validate_section(out, written, &sh) != HFSSS_OK);
}

int main(void)
{
    test_header_init_sets_magic_and_version();
    test_section_round_trip_validates_crc();
    return 0;
}
