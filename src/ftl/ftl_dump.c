#include "ftl/ftl_dump.h"

#include <string.h>

int ftl_dump_header_init(struct ftl_dump_file_header *hdr,
                         u64 total_lbas, u64 page_size,
                         u64 snapshot_sequence)
{
    if (!hdr || total_lbas == 0 || page_size == 0) {
        return HFSSS_ERR_INVAL;
    }

    memset(hdr, 0, sizeof(*hdr));
    hdr->magic = FTL_DUMP_MAGIC;
    hdr->version = FTL_DUMP_VERSION;
    hdr->header_size = sizeof(*hdr);
    hdr->created_ns = get_time_ns();
    hdr->total_lbas = total_lbas;
    hdr->page_size = page_size;
    hdr->snapshot_sequence = snapshot_sequence;
    return HFSSS_OK;
}

int ftl_dump_section_crc(const void *data, u64 len, u32 *crc_out)
{
    if (!data || !crc_out) {
        return HFSSS_ERR_INVAL;
    }

    *crc_out = hfsss_crc32(data, (size_t)len);
    return HFSSS_OK;
}
