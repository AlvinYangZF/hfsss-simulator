/*
 * HFSSS_FAST_TIMING contract tests.
 *
 * Verifies that with HFSSS_FAST_TIMING=1:
 *   - array-busy / EAT wall waits do not burn wall-clock NAND budgets
 *   - EAT timestamps still advance so same-plane ops stay ordered
 *
 * Default (unset) behavior is exercised lightly: a single program under
 * wall timing must take a measurable fraction of the model prog latency.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/common.h"
#include "media/cmd_engine.h"
#include "media/eat.h"
#include "media/media.h"
#include "media/nand_profile.h"
#include "media/timing.h"

static int g_pass;
static int g_fail;

#define TEST_ASSERT(cond, msg)                                                 \
    do {                                                                       \
        if (cond) {                                                            \
            printf("  [PASS] %s\n", msg);                                      \
            g_pass++;                                                          \
        } else {                                                               \
            printf("  [FAIL] %s (line %d)\n", msg, __LINE__);                  \
            g_fail++;                                                          \
        }                                                                      \
    } while (0)

static struct media_config tiny_cfg(void)
{
    struct media_config cfg = {
        .channel_count = 1,
        .chips_per_channel = 1,
        .dies_per_chip = 1,
        .planes_per_die = 1,
        .blocks_per_plane = 8,
        .pages_per_block = 16,
        .page_size = 4096,
        .spare_size = 64,
        .nand_type = NAND_TYPE_TLC,
        .profile_explicit = true,
        .profile_id = NAND_PROFILE_GENERIC_ONFI_TLC,
    };
    return cfg;
}

static void test_fast_timing_skips_wall_and_advances_eat(void)
{
    printf("\n=== FAST_TIMING=1: wall skip + EAT advances ===\n");

    setenv("HFSSS_FAST_TIMING", "1", 1);
    nand_cmd_engine_reset_fast_timing_cache_for_testing();

    struct media_ctx ctx;
    struct media_config cfg = tiny_cfg();
    TEST_ASSERT(media_init(&ctx, &cfg) == HFSSS_OK, "media_init OK");
    if (!ctx.initialized) {
        unsetenv("HFSSS_FAST_TIMING");
        nand_cmd_engine_reset_fast_timing_cache_for_testing();
        return;
    }

    u8 buf[4096];
    memset(buf, 0xA5, sizeof(buf));

    /* Pre-erase a few blocks so programs succeed, then reset EAT so the
     * subsequent programs are what advance the timeline (erase alone would
     * already leave EAT far in the future). */
    for (u32 b = 0; b < 4; b++) {
        TEST_ASSERT(media_nand_erase(&ctx, 0, 0, 0, 0, b) == HFSSS_OK, "pre-erase OK");
    }
    eat_reset(ctx.eat);

    u64 eat_before = eat_get_max(ctx.eat, OP_PROGRAM, 0, 0, 0, 0);
    u64 t0 = get_time_ns();

    /* Many programs: under wall timing this would be hundreds of ms+;
     * under FAST_TIMING it must finish well under one TLC prog latency. */
    const int N = 64;
    int ok = 1;
    for (int i = 0; i < N; i++) {
        int rc = media_nand_program(&ctx, 0, 0, 0, 0, (u32)(i % 4), (u32)(i % 8), buf, NULL);
        if (rc != HFSSS_OK) {
            ok = 0;
            break;
        }
    }
    u64 elapsed = get_time_ns() - t0;
    u64 one_prog = timing_get_prog_latency(ctx.timing, 0);
    u64 eat_after = eat_get_max(ctx.eat, OP_PROGRAM, 0, 0, 0, 0);

    TEST_ASSERT(ok, "64 fast programs all return OK");
    TEST_ASSERT(elapsed < one_prog,
                "64 programs finish faster than one wall TLC prog latency");
    TEST_ASSERT(eat_after > eat_before, "EAT advanced after programs");
    TEST_ASSERT(eat_after > t0, "EAT deadline is in the future relative to start");

    printf("  (elapsed=%llu ns, one_prog=%llu ns, eat_delta=%llu)\n",
           (unsigned long long)elapsed, (unsigned long long)one_prog,
           (unsigned long long)(eat_after - eat_before));

    media_cleanup(&ctx);
    unsetenv("HFSSS_FAST_TIMING");
    nand_cmd_engine_reset_fast_timing_cache_for_testing();
}

static void test_default_timing_waits_wall(void)
{
    printf("\n=== FAST_TIMING unset: wall wait still applies ===\n");

    unsetenv("HFSSS_FAST_TIMING");
    nand_cmd_engine_reset_fast_timing_cache_for_testing();

    struct media_ctx ctx;
    struct media_config cfg = tiny_cfg();
    TEST_ASSERT(media_init(&ctx, &cfg) == HFSSS_OK, "media_init OK");
    if (!ctx.initialized) {
        return;
    }

    u8 buf[4096];
    memset(buf, 0x5A, sizeof(buf));
    TEST_ASSERT(media_nand_erase(&ctx, 0, 0, 0, 0, 0) == HFSSS_OK, "pre-erase OK");

    u64 one_prog = timing_get_prog_latency(ctx.timing, 0);
    u64 t0 = get_time_ns();
    int rc = media_nand_program(&ctx, 0, 0, 0, 0, 0, 0, buf, NULL);
    u64 elapsed = get_time_ns() - t0;

    TEST_ASSERT(rc == HFSSS_OK, "single program OK under wall timing");
    /* Allow some scheduling slack but require a real wait. */
    TEST_ASSERT(elapsed >= one_prog / 2,
                "wall-timing program waits a substantial fraction of prog latency");

    printf("  (elapsed=%llu ns, one_prog=%llu ns)\n",
           (unsigned long long)elapsed, (unsigned long long)one_prog);

    media_cleanup(&ctx);
}

int main(void)
{
    printf("========================================\n");
    printf("HFSSS cmd_engine FAST_TIMING tests\n");
    printf("========================================\n");

    test_fast_timing_skips_wall_and_advances_eat();
    test_default_timing_waits_wall();

    printf("\n========================================\n");
    printf("Results: %d passed, %d failed\n", g_pass, g_fail);
    printf("========================================\n");
    return g_fail ? 1 : 0;
}
