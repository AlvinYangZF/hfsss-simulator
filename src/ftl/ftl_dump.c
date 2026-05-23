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
    if ((!data && len != 0) || !crc_out) {
        return HFSSS_ERR_INVAL;
    }

    *crc_out = hfsss_crc32(data, (size_t)len);
    return HFSSS_OK;
}

int ftl_dump_write_section_to_mem(u8 *dst, u64 dst_len,
                                  enum ftl_dump_section_type type,
                                  const void *payload, u64 payload_len,
                                  u64 base_sequence, u64 end_sequence,
                                  struct ftl_dump_section_header *out_hdr,
                                  u64 *written_out)
{
    struct ftl_dump_section_header hdr;
    u64 total_len = sizeof(hdr) + payload_len;
    int ret;

    if (!dst || (!payload && payload_len != 0) || !out_hdr || !written_out) {
        return HFSSS_ERR_INVAL;
    }
    if (dst_len < sizeof(hdr) || payload_len > dst_len - sizeof(hdr)) {
        return HFSSS_ERR_NOSPC;
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.type = (u32)type;
    hdr.version = FTL_DUMP_VERSION;
    hdr.offset = sizeof(hdr);
    hdr.length = payload_len;
    hdr.record_count = payload_len == 0 ? 0 : 1;
    hdr.base_sequence = base_sequence;
    hdr.end_sequence = end_sequence;

    ret = ftl_dump_section_crc(payload, payload_len, &hdr.crc32);
    if (ret != HFSSS_OK) {
        return ret;
    }

    memcpy(dst, &hdr, sizeof(hdr));
    if (payload_len != 0) {
        memcpy(dst + sizeof(hdr), payload, (size_t)payload_len);
    }
    *out_hdr = hdr;
    *written_out = total_len;
    return HFSSS_OK;
}

int ftl_dump_validate_section(const u8 *src, u64 src_len,
                              struct ftl_dump_section_header *hdr_out)
{
    struct ftl_dump_section_header hdr;
    u32 crc = 0;
    int ret;

    if (!src || !hdr_out || src_len < sizeof(hdr)) {
        return HFSSS_ERR_INVAL;
    }

    memcpy(&hdr, src, sizeof(hdr));
    if (hdr.version != FTL_DUMP_VERSION) {
        return HFSSS_ERR_INVAL;
    }
    if (hdr.offset < sizeof(hdr) || hdr.offset > src_len) {
        return HFSSS_ERR_INVAL;
    }
    if (hdr.length > src_len - hdr.offset) {
        return HFSSS_ERR_INVAL;
    }

    ret = ftl_dump_section_crc(src + hdr.offset, hdr.length, &crc);
    if (ret != HFSSS_OK) {
        return ret;
    }
    if (crc != hdr.crc32) {
        return HFSSS_ERR_IO;
    }

    *hdr_out = hdr;
    return HFSSS_OK;
}
