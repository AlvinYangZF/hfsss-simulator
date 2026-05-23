#include <stdio.h>
#include <string.h>

#include "ftl/ftl_map.h"

static int total = 0, passed = 0, failed = 0;

#define TEST_ASSERT(cond, msg) do { \
    total++; \
    if (cond) { printf("  [PASS] %s\n", msg); passed++; } \
    else      { printf("  [FAIL] %s\n", msg); failed++; } \
} while (0)

static void test_lookup_update_trim(void)
{
    printf("\n=== ftl_map lookup/update/trim ===\n");

    struct ftl_map_ctx map;
    union ppn ppn_a, ppn_b, got, old;
    memset(&map, 0, sizeof(map));
    ppn_a.raw = 0x1234;
    ppn_b.raw = 0x5678;
    got.raw = 0;
    old.raw = 0;

    TEST_ASSERT(ftl_map_init(&map, 4096) == HFSSS_OK,
                "map init succeeds");
    TEST_ASSERT(ftl_map_lookup(&map, 10, &got) == HFSSS_ERR_NOENT,
                "empty lookup returns NOENT");

    TEST_ASSERT(ftl_map_update(&map, 10, ppn_a, &old) == HFSSS_OK,
                "first update succeeds");
    TEST_ASSERT(old.raw == 0, "first update has no old ppn");
    TEST_ASSERT(ftl_map_lookup(&map, 10, &got) == HFSSS_OK &&
                got.raw == ppn_a.raw,
                "lookup returns first ppn");

    TEST_ASSERT(ftl_map_update(&map, 10, ppn_b, &old) == HFSSS_OK &&
                old.raw == ppn_a.raw,
                "second update returns old ppn");
    TEST_ASSERT(ftl_map_lookup(&map, 10, &got) == HFSSS_OK &&
                got.raw == ppn_b.raw,
                "lookup returns second ppn");

    TEST_ASSERT(ftl_map_trim(&map, 10, &old) == HFSSS_OK &&
                old.raw == ppn_b.raw,
                "trim returns old ppn");
    TEST_ASSERT(ftl_map_lookup(&map, 10, &got) == HFSSS_ERR_NOENT,
                "trimmed lookup returns NOENT");

    ftl_map_cleanup(&map);
}

static void test_p2l_collision_lookup(void)
{
    printf("\n=== ftl_map P2L collision lookup ===\n");

    struct ftl_map_ctx map;
    union ppn ppn_a, ppn_b;
    u64 lba = 0;
    memset(&map, 0, sizeof(map));

    TEST_ASSERT(ftl_map_init(&map, 64) == HFSSS_OK,
                "collision map init succeeds");

    ppn_a.raw = 0x21;
    ppn_b.raw = ppn_a.raw + map.p2l.capacity;

    TEST_ASSERT(ftl_map_update(&map, 3, ppn_a, NULL) == HFSSS_OK,
                "insert first colliding ppn");
    TEST_ASSERT(ftl_map_update(&map, 4, ppn_b, NULL) == HFSSS_OK,
                "insert second colliding ppn");

    TEST_ASSERT(ftl_map_reverse_lookup(&map, ppn_a, &lba) == HFSSS_OK &&
                lba == 3,
                "reverse lookup finds first colliding ppn");
    TEST_ASSERT(ftl_map_reverse_lookup(&map, ppn_b, &lba) == HFSSS_OK &&
                lba == 4,
                "reverse lookup finds second colliding ppn");

    TEST_ASSERT(ftl_map_trim(&map, 3, NULL) == HFSSS_OK,
                "trim first colliding ppn");
    TEST_ASSERT(ftl_map_reverse_lookup(&map, ppn_a, &lba) == HFSSS_ERR_NOENT,
                "trim removes first reverse mapping");
    TEST_ASSERT(ftl_map_reverse_lookup(&map, ppn_b, &lba) == HFSSS_OK &&
                lba == 4,
                "second reverse mapping survives tombstone");

    ftl_map_cleanup(&map);
}

static void test_update_if_equal(void)
{
    printf("\n=== ftl_map update_if_equal ===\n");

    struct ftl_map_ctx map;
    union ppn src, dst, other, got;
    bool updated = false;
    memset(&map, 0, sizeof(map));
    src.raw = 0x100;
    dst.raw = 0x200;
    other.raw = 0x300;

    TEST_ASSERT(ftl_map_init(&map, 128) == HFSSS_OK,
                "CAS map init succeeds");
    TEST_ASSERT(ftl_map_update(&map, 11, src, NULL) == HFSSS_OK,
                "seed source mapping");
    TEST_ASSERT(ftl_map_update_if_equal(&map, 11, src, dst, &updated) == HFSSS_OK &&
                updated,
                "CAS swaps matching mapping");
    TEST_ASSERT(ftl_map_lookup(&map, 11, &got) == HFSSS_OK &&
                got.raw == dst.raw,
                "CAS installed destination");

    TEST_ASSERT(ftl_map_update(&map, 11, other, NULL) == HFSSS_OK,
                "seed conflicting host write");
    updated = true;
    TEST_ASSERT(ftl_map_update_if_equal(&map, 11, dst, src, &updated) == HFSSS_OK &&
                !updated,
                "CAS skips conflicting mapping");
    TEST_ASSERT(ftl_map_lookup(&map, 11, &got) == HFSSS_OK &&
                got.raw == other.raw,
                "CAS leaves conflicting mapping intact");

    ftl_map_cleanup(&map);
}

int main(void)
{
    printf("FTL runtime map tests\n");
    printf("=====================\n");

    test_lookup_update_trim();
    test_p2l_collision_lookup();
    test_update_if_equal();

    printf("\n========================================\n");
    printf("Tests run: %d, Passed: %d, Failed: %d\n", total, passed, failed);
    printf("========================================\n");

    return failed == 0 ? 0 : 1;
}
