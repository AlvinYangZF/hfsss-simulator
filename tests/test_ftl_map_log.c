#include <stdio.h>
#include <string.h>

#include "ftl/ftl_map_log.h"

static int total = 0, passed = 0, failed = 0;

#define TEST_ASSERT(cond, msg) do { \
    total++; \
    if (cond) { printf("  [PASS] %s\n", msg); passed++; } \
    else      { printf("  [FAIL] %s\n", msg); failed++; } \
} while (0)

static void test_ring_snapshot_keeps_newest_records(void)
{
    printf("\n=== ftl_map_log ring snapshot ===\n");

    struct ftl_map_log log;
    struct ftl_map_log_record records[4];
    u64 count = 0;
    u64 lost = 0;
    memset(&log, 0, sizeof(log));
    memset(records, 0, sizeof(records));

    TEST_ASSERT(ftl_map_log_init(&log, 4) == HFSSS_OK,
                "map log init succeeds");

    for (u64 i = 1; i <= 5; i++) {
        union ppn old_ppn, new_ppn;
        old_ppn.raw = i * 10;
        new_ppn.raw = i * 100;
        TEST_ASSERT(ftl_map_log_append(&log, FTL_MAP_LOG_WRITE, i,
                                       old_ppn, new_ppn, NULL) == HFSSS_OK,
                    "append map log record");
    }

    TEST_ASSERT(ftl_map_log_snapshot(&log, records, 4, &count, &lost) == HFSSS_OK,
                "snapshot succeeds");
    TEST_ASSERT(count == 4, "snapshot returns newest four records");
    TEST_ASSERT(lost == 1, "lost count tracks overwritten record");
    for (u64 i = 0; i < count; i++) {
        TEST_ASSERT(records[i].seq == i + 2,
                    "snapshot records are ordered by sequence");
        TEST_ASSERT(records[i].lba == i + 2,
                    "snapshot preserves LBA");
    }

    ftl_map_log_cleanup(&log);
}

int main(void)
{
    printf("FTL map mutation log tests\n");
    printf("==========================\n");

    test_ring_snapshot_keeps_newest_records();

    printf("\n========================================\n");
    printf("Tests run: %d, Passed: %d, Failed: %d\n", total, passed, failed);
    printf("========================================\n");

    return failed == 0 ? 0 : 1;
}
