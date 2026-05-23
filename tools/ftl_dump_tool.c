#include "ftl/ftl_dump.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *prog)
{
    printf("usage:\n");
    printf("  %s inspect <dump.ftld>\n", prog);
    printf("  %s rebuild <dump.ftld> --summary <summary.json>\n", prog);
    printf("  %s compare-p2l <dump.ftld> --summary <summary.json>\n", prog);
}

static int read_file(const char *path, u8 **data_out, u64 *len_out)
{
    FILE *f;
    long size;
    u8 *data;

    if (!path || !data_out || !len_out) {
        return HFSSS_ERR_INVAL;
    }

    f = fopen(path, "rb");
    if (!f) {
        return HFSSS_ERR_IO;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return HFSSS_ERR_IO;
    }
    size = ftell(f);
    if (size < 0) {
        fclose(f);
        return HFSSS_ERR_IO;
    }
    rewind(f);

    data = malloc((size_t)size);
    if (!data) {
        fclose(f);
        return HFSSS_ERR_NOMEM;
    }
    if (size != 0 && fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data);
        fclose(f);
        return HFSSS_ERR_IO;
    }
    fclose(f);

    *data_out = data;
    *len_out = (u64)size;
    return HFSSS_OK;
}

static int write_summary(const char *path,
                         const struct ftl_dump_rebuild_report *report)
{
    FILE *f;
    char json[1024];
    int ret;

    if (!path || !report) {
        return HFSSS_ERR_INVAL;
    }

    ret = ftl_dump_rebuild_report_json(report, json, sizeof(json));
    if (ret != HFSSS_OK) {
        return ret;
    }

    f = fopen(path, "wb");
    if (!f) {
        return HFSSS_ERR_IO;
    }
    fputs(json, f);
    fclose(f);
    return HFSSS_OK;
}

static int inspect_dump(const char *path)
{
    struct ftl_dump_file_header hdr;
    u8 *data = NULL;
    u64 len = 0;
    u64 pos;
    int ret;

    ret = read_file(path, &data, &len);
    if (ret != HFSSS_OK) {
        return ret;
    }
    if (len < sizeof(hdr)) {
        free(data);
        return HFSSS_ERR_INVAL;
    }

    memcpy(&hdr, data, sizeof(hdr));
    printf("magic=0x%08x\n", hdr.magic);
    printf("version=%u\n", hdr.version);
    printf("section_count=%u\n", hdr.section_count);
    printf("snapshot_sequence=%llu\n",
           (unsigned long long)hdr.snapshot_sequence);

    pos = hdr.header_size;
    for (u32 i = 0; i < hdr.section_count && pos < len; i++) {
        struct ftl_dump_section_header sh;
        int vret = ftl_dump_validate_section(data + pos, len - pos, &sh);

        if (vret != HFSSS_OK) {
            printf("section[%u].crc=bad\n", i);
            free(data);
            return vret;
        }
        printf("section[%u].type=%u records=%llu crc=ok\n",
               i, sh.type, (unsigned long long)sh.record_count);
        pos += sh.offset + sh.length;
    }

    free(data);
    return HFSSS_OK;
}

static int parse_rebuild_args(int argc, char **argv,
                              const char **dump_path,
                              const char **summary_path)
{
    if (!argv || !dump_path || !summary_path) {
        return HFSSS_ERR_INVAL;
    }
    if (argc != 5 || strcmp(argv[3], "--summary") != 0 ||
        argv[4][0] == '\0') {
        return HFSSS_ERR_INVAL;
    }

    *dump_path = argv[2];
    *summary_path = argv[4];
    return HFSSS_OK;
}

static int rebuild_dump(int argc, char **argv)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_rebuild_report report;
    const char *dump_path = NULL;
    const char *summary = NULL;
    u8 *data = NULL;
    u64 len = 0;
    int ret;

    ret = parse_rebuild_args(argc, argv, &dump_path, &summary);
    if (ret != HFSSS_OK) {
        return ret;
    }

    memset(&rebuild, 0, sizeof(rebuild));
    memset(&report, 0, sizeof(report));

    ret = read_file(dump_path, &data, &len);
    if (ret != HFSSS_OK) {
        return ret;
    }
    ret = ftl_dump_rebuild_from_buffer(&rebuild, data, len);
    free(data);
    if (ret != HFSSS_OK) {
        return ret;
    }
    ret = ftl_dump_rebuild_compare_p2l_debug(&rebuild, NULL, 0, &report);
    if (ret == HFSSS_OK) {
        ret = write_summary(summary, &report);
    }
    ftl_dump_rebuild_cleanup(&rebuild);
    return ret;
}

int main(int argc, char **argv)
{
    int ret;

    if (argc < 2 || strcmp(argv[1], "--help") == 0 ||
        strcmp(argv[1], "-h") == 0) {
        usage(argv[0]);
        return 0;
    }

    if (strcmp(argv[1], "inspect") == 0 && argc == 3) {
        ret = inspect_dump(argv[2]);
    } else if (strcmp(argv[1], "rebuild") == 0 ||
               strcmp(argv[1], "compare-p2l") == 0) {
        ret = rebuild_dump(argc, argv);
    } else {
        usage(argv[0]);
        return 1;
    }

    if (ret != HFSSS_OK) {
        fprintf(stderr, "ftl-dump-tool: command failed (%d, errno=%d)\n",
                ret, errno);
        return 1;
    }

    return 0;
}
