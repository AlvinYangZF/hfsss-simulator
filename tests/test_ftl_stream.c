#include <stdio.h>
#include <string.h>

#include "ftl/ftl_stream.h"

static int total = 0, passed = 0, failed = 0;

#define TEST_ASSERT(cond, msg) do { \
    total++; \
    if (cond) { printf("  [PASS] %s\n", msg); passed++; } \
    else      { printf("  [FAIL] %s\n", msg); failed++; } \
} while (0)

static void test_stream_selection(void)
{
    printf("\n=== ftl_stream selection ===\n");

    struct ftl_stream_mgr mgr;
    struct ftl_stream *stream;
    memset(&mgr, 0, sizeof(mgr));

    TEST_ASSERT(ftl_stream_mgr_init(&mgr, 2) == HFSSS_OK,
                "stream manager init succeeds");

    stream = ftl_stream_select_host_write(&mgr, 100, false);
    TEST_ASSERT(stream && stream->id == FTL_STREAM_DEFAULT,
                "first random write maps to default stream");

    for (u64 lba = 101; lba < 133; lba++) {
        stream = ftl_stream_select_host_write(&mgr, lba, false);
    }
    TEST_ASSERT(stream && stream->id == FTL_STREAM_SEQ,
                "32 sequential writes map to sequential stream");

    stream = ftl_stream_select_host_write(&mgr, 120, true);
    TEST_ASSERT(stream && stream->id == FTL_STREAM_HOT,
                "overwrite maps to hot stream");

    stream = ftl_stream_select_gc(&mgr);
    TEST_ASSERT(stream && stream->id == FTL_STREAM_GC,
                "GC maps to GC stream");

    TEST_ASSERT(ftl_stream_open_host_count(&mgr) == 0,
                "no host stream is open before placement");
    TEST_ASSERT(mgr.max_open_host_streams == 2,
                "max open host stream limit is stored");

    ftl_stream_mgr_cleanup(&mgr);
}

int main(void)
{
    printf("FTL stream manager tests\n");
    printf("========================\n");

    test_stream_selection();

    printf("\n========================================\n");
    printf("Tests run: %d, Passed: %d, Failed: %d\n", total, passed, failed);
    printf("========================================\n");

    return failed == 0 ? 0 : 1;
}
