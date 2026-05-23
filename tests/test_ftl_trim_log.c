#include <stdio.h>
#include <string.h>

#include "ftl/ftl_trim_log.h"

static int total = 0, passed = 0, failed = 0;

#define TEST_ASSERT(cond, msg) do { \
    total++; \
    if (cond) { printf("  [PASS] %s\n", msg); passed++; } \
    else      { printf("  [FAIL] %s\n", msg); failed++; } \
} while (0)

static void test_coalescing(void)
{
    printf("\n=== ftl_trim_log coalescing ===\n");

    struct ftl_trim_log log;
    struct ftl_trim_range ranges[4];
    u64 count = 0;
    memset(&log, 0, sizeof(log));
    memset(ranges, 0, sizeof(ranges));

    TEST_ASSERT(ftl_trim_log_init(&log, 8) == HFSSS_OK,
                "trim log init succeeds");

    TEST_ASSERT(ftl_trim_log_append(&log, 100, 20) == HFSSS_OK,
                "append [100,120)");
    TEST_ASSERT(ftl_trim_log_append(&log, 120, 20) == HFSSS_OK,
                "append adjacent [120,140)");
    TEST_ASSERT(ftl_trim_log_snapshot(&log, ranges, 4, &count) == HFSSS_OK,
                "snapshot adjacent range");
    TEST_ASSERT(count == 1 && ranges[0].start_lba == 100 && ranges[0].count == 40,
                "adjacent ranges coalesce");

    TEST_ASSERT(ftl_trim_log_append(&log, 200, 20) == HFSSS_OK,
                "append [200,220)");
    TEST_ASSERT(ftl_trim_log_append(&log, 210, 20) == HFSSS_OK,
                "append overlapping [210,230)");
    TEST_ASSERT(ftl_trim_log_snapshot(&log, ranges, 4, &count) == HFSSS_OK,
                "snapshot overlapping range");
    TEST_ASSERT(count == 2 && ranges[1].start_lba == 200 && ranges[1].count == 30,
                "overlapping ranges coalesce");

    TEST_ASSERT(ftl_trim_log_append(&log, 300, 20) == HFSSS_OK,
                "append [300,320)");
    TEST_ASSERT(ftl_trim_log_append(&log, 330, 10) == HFSSS_OK,
                "append disjoint [330,340)");
    TEST_ASSERT(ftl_trim_log_snapshot(&log, ranges, 4, &count) == HFSSS_OK,
                "snapshot disjoint ranges");
    TEST_ASSERT(count == 4, "disjoint ranges remain separate");

    ftl_trim_log_cleanup(&log);
}

int main(void)
{
    printf("FTL trim range log tests\n");
    printf("========================\n");

    test_coalescing();

    printf("\n========================================\n");
    printf("Tests run: %d, Passed: %d, Failed: %d\n", total, passed, failed);
    printf("========================================\n");

    return failed == 0 ? 0 : 1;
}
