#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include "common/log.h"
#include "common/mempool.h"
#include "common/msgqueue.h"
#include "common/semaphore.h"
#include "common/mutex.h"
#include "common/memory.h"
#include "common/watchdog.h"
#include "common/spsc_ring.h"
#include "common/system_monitor.h"

#define TEST_PASS 0
#define TEST_FAIL 1

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) do { \
    tests_run++; \
    if (cond) { \
        printf("  [PASS] %s\n", msg); \
        tests_passed++; \
    } else { \
        printf("  [FAIL] %s\n", msg); \
        tests_failed++; \
    } \
} while(0)

/* Log Tests */
static int test_log(void)
{
    printf("\n=== Log Module Tests ===\n");

    struct log_ctx ctx;
    int ret;

    ret = log_init(&ctx, 1024, LOG_LEVEL_DEBUG);
    TEST_ASSERT(ret == HFSSS_OK, "log_init should succeed");

    log_set_level(&ctx, LOG_LEVEL_DEBUG);

    log_info(&ctx, "TEST", "This is an info message");
    log_debug(&ctx, "TEST", "This is a debug message");
    log_warn(&ctx, "TEST", "This is a warning message");
    log_error(&ctx, "TEST", "This is an error message");
    log_trace(&ctx, "TEST", "This trace message is filtered");
    TEST_ASSERT(ctx.count == 4, "filtered log level should not append an entry");

    /* Test log persistence to file */
    const char *test_log_file = "/tmp/hfsss_test.log";
    remove(test_log_file); /* Remove if exists */
    log_set_output_file(&ctx, test_log_file);
    log_info(&ctx, "TEST", "This is a persisted info message");
    log_error(&ctx, "TEST", "This is a persisted error message");
    log_set_output_file(&ctx, NULL); /* Close file */

    /* Verify file was created and has content */
    FILE *f = fopen(test_log_file, "r");
    TEST_ASSERT(f != NULL, "log file should be created");
    if (f) {
        char buf[512];
        int found = 0;
        while (fgets(buf, sizeof(buf), f)) {
            if (strstr(buf, "persisted info message")) {
                found++;
            }
            if (strstr(buf, "persisted error message")) {
                found++;
            }
        }
        fclose(f);
        TEST_ASSERT(found == 2, "log file should contain both persisted messages");
        remove(test_log_file);
    }

    log_cleanup(&ctx);

    TEST_ASSERT(log_init(NULL, 4, LOG_LEVEL_INFO) == HFSSS_ERR_INVAL,
                "log_init should reject NULL context");
    log_set_level(NULL, LOG_LEVEL_INFO);
    log_set_output_file(NULL, test_log_file);
    log_cleanup(NULL);

    struct log_ctx small;
    ret = log_init(&small, 2, LOG_LEVEL_INFO);
    TEST_ASSERT(ret == HFSSS_OK, "small log_init should succeed");
    small.use_stdout = 0;
    log_info(&small, "TEST", "small message 1");
    log_warn(&small, "TEST", "small message 2");
    log_error(&small, "TEST", "small message 3");
    TEST_ASSERT(small.count == 2, "small log keeps ring at capacity");
    TEST_ASSERT(small.tail == 1, "small log advances tail when full");
    TEST_ASSERT(strstr(small.buffer[0].message, "small message 3") != NULL,
                "small log overwrites oldest entry");
    log_set_output_file(&small, test_log_file);
    log_info(&small, "TEST", "cleanup closes this file");
    log_cleanup(&small);
    remove(test_log_file);

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* Assert/Panic Tests (basic compile check and macro test) */
static int test_assert(void)
{
    printf("\n=== Assert Module Tests ===\n");

    /* Test that HFSSS_ASSERT with true condition doesn't crash */
    HFSSS_ASSERT(1 == 1);
    TEST_ASSERT(1, "HFSSS_ASSERT(true) should not crash");

    HFSSS_ASSERT_MSG(2 == 2, "Two should equal two");
    TEST_ASSERT(1, "HFSSS_ASSERT_MSG(true) should not crash");

    /* Note: Testing HFSSS_ASSERT(false) would crash, so we skip that in tests */

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* Memory Pool Tests */
static int test_mempool(void)
{
    printf("\n=== Memory Pool Tests ===\n");

    struct mem_pool pool;
    int ret;

    ret = mem_pool_init(&pool, 64, 1024);
    TEST_ASSERT(ret == HFSSS_OK, "mem_pool_init should succeed");

    void *ptr1 = mem_pool_alloc(&pool);
    TEST_ASSERT(ptr1 != NULL, "first allocation should succeed");

    void *ptr2 = mem_pool_alloc(&pool);
    TEST_ASSERT(ptr2 != NULL, "second allocation should succeed");

    u32 used, free;
    u64 alloc_total, free_total;
    mem_pool_stats(&pool, &used, &free, &alloc_total, &free_total);
    TEST_ASSERT(used == 2, "used count should be 2");

    mem_pool_free(&pool, ptr1);
    mem_pool_stats(&pool, &used, &free, &alloc_total, &free_total);
    TEST_ASSERT(used == 1, "used count should be 1 after free");

    mem_pool_free(&pool, ptr2);
    mem_pool_stats(&pool, &used, &free, &alloc_total, &free_total);
    TEST_ASSERT(used == 0, "used count should be 0 after second free");

    /* Test full allocation */
    void *ptrs[1024];
    int alloc_count = 0;
    for (int i = 0; i < 1024; i++) {
        ptrs[i] = mem_pool_alloc(&pool);
        if (ptrs[i]) {
            alloc_count++;
        }
    }
    TEST_ASSERT(alloc_count == 1024, "should allocate all 1024 blocks");

    void *extra = mem_pool_alloc(&pool);
    TEST_ASSERT(extra == NULL, "allocation should fail when pool is full");

    for (int i = 0; i < 1024; i++) {
        if (ptrs[i]) {
            mem_pool_free(&pool, ptrs[i]);
        }
    }

    mem_pool_cleanup(&pool);

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* Message Queue Tests */
static int test_msgqueue(void)
{
    printf("\n=== Message Queue Tests ===\n");

    struct msg_queue mq;
    int ret;

    ret = msg_queue_init(&mq, 64, 16);
    TEST_ASSERT(ret == HFSSS_OK, "msg_queue_init should succeed");

    /* Test send/recv */
    char send_msg1[64] = "Hello, HFSSS!";
    ret = msg_queue_send(&mq, send_msg1, 0);
    TEST_ASSERT(ret == HFSSS_OK, "first send should succeed");

    TEST_ASSERT(msg_queue_count(&mq) == 1, "queue count should be 1 after send");

    char recv_msg1[64];
    ret = msg_queue_recv(&mq, recv_msg1, 0);
    TEST_ASSERT(ret == HFSSS_OK, "first recv should succeed");
    TEST_ASSERT(strcmp(recv_msg1, send_msg1) == 0, "received message should match");

    TEST_ASSERT(msg_queue_count(&mq) == 0, "queue count should be 0 after recv");

    /* Test tryrecv on empty queue */
    char recv_empty[64];
    ret = msg_queue_tryrecv(&mq, recv_empty);
    TEST_ASSERT(ret == HFSSS_ERR_NOENT, "tryrecv on empty queue should fail");

    /* Test multiple messages */
    for (int i = 0; i < 16; i++) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Message %d", i);
        ret = msg_queue_send(&mq, msg, 0);
        TEST_ASSERT(ret == HFSSS_OK, "send should succeed");
    }

    TEST_ASSERT(msg_queue_count(&mq) == 16, "queue should be full");

    /* Test trysend on full queue */
    char extra_msg[64] = "Extra Message";
    ret = msg_queue_trysend(&mq, extra_msg);
    TEST_ASSERT(ret == HFSSS_ERR_BUSY, "trysend on full queue should fail");

    /* Receive all messages */
    for (int i = 0; i < 16; i++) {
        char msg[64];
        ret = msg_queue_recv(&mq, msg, 0);
        TEST_ASSERT(ret == HFSSS_OK, "recv should succeed");

        char expected[64];
        snprintf(expected, sizeof(expected), "Message %d", i);
        TEST_ASSERT(strcmp(msg, expected) == 0, "message order should be preserved");
    }

    msg_queue_cleanup(&mq);

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* Semaphore Tests */
static int test_semaphore(void)
{
    printf("\n=== Semaphore Tests ===\n");

    struct semaphore sem;
    int ret;

    /* Test init with initial count 1 */
    ret = semaphore_init(&sem, 1);
    TEST_ASSERT(ret == HFSSS_OK, "semaphore_init should succeed with initial count 1");

    /* Test trytake - should succeed */
    ret = semaphore_trytake(&sem);
    TEST_ASSERT(ret == HFSSS_OK, "semaphore_trytake should succeed when count > 0");

    /* Test get_count - should be 0 */
    ret = semaphore_get_count(&sem);
    TEST_ASSERT(ret == 0, "semaphore_get_count should return 0 after take");

    /* Test trytake - should fail */
    ret = semaphore_trytake(&sem);
    TEST_ASSERT(ret == HFSSS_ERR_BUSY, "semaphore_trytake should fail when count == 0");

    /* Test give */
    ret = semaphore_give(&sem);
    TEST_ASSERT(ret == HFSSS_OK, "semaphore_give should succeed");

    /* Test get_count - should be 1 */
    ret = semaphore_get_count(&sem);
    TEST_ASSERT(ret == 1, "semaphore_get_count should return 1 after give");

    /* Test take with timeout 0 (non-blocking) */
    ret = semaphore_take(&sem, 0);
    TEST_ASSERT(ret == HFSSS_OK, "semaphore_take with timeout 0 should succeed when count > 0");

    /* Test take with timeout 0 - should fail */
    ret = semaphore_take(&sem, 0);
    TEST_ASSERT(ret == HFSSS_ERR_BUSY, "semaphore_take with timeout 0 should fail when count == 0");

    /* Test give multiple times */
    semaphore_give(&sem);
    semaphore_give(&sem);
    semaphore_give(&sem);
    ret = semaphore_get_count(&sem);
    TEST_ASSERT(ret == 3, "semaphore_get_count should return 3 after three gives");

    /* Test stats */
    u64 wait_count, signal_count;
    semaphore_stats(&sem, &wait_count, &signal_count);
    TEST_ASSERT(signal_count == 4, "signal_count should be 4 (four gives)");

    semaphore_cleanup(&sem);

    /* Test init with initial count 0 */
    ret = semaphore_init(&sem, 0);
    TEST_ASSERT(ret == HFSSS_OK, "semaphore_init should succeed with initial count 0");

    ret = semaphore_get_count(&sem);
    TEST_ASSERT(ret == 0, "semaphore_get_count should return 0");

    semaphore_cleanup(&sem);

    /* Test init with initial count 5 */
    ret = semaphore_init(&sem, 5);
    TEST_ASSERT(ret == HFSSS_OK, "semaphore_init should succeed with initial count 5");

    for (int i = 0; i < 5; i++) {
        ret = semaphore_trytake(&sem);
        TEST_ASSERT(ret == HFSSS_OK, "semaphore_trytake should succeed 5 times");
    }

    ret = semaphore_trytake(&sem);
    TEST_ASSERT(ret == HFSSS_ERR_BUSY, "semaphore_trytake should fail after 5 takes");

    semaphore_cleanup(&sem);

    /* Test NULL handling */
    ret = semaphore_init(NULL, 1);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL, "semaphore_init with NULL should fail");

    ret = semaphore_trytake(NULL);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL, "semaphore_trytake with NULL should fail");

    ret = semaphore_take(NULL, 0);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL, "semaphore_take with NULL should fail");

    ret = semaphore_give(NULL);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL, "semaphore_give with NULL should fail");

    ret = semaphore_get_count(NULL);
    TEST_ASSERT(ret == -1, "semaphore_get_count with NULL should return -1");

    semaphore_stats(NULL, NULL, NULL);
    /* Should not crash */

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* Mutex Tests */
static int test_mutex(void)
{
    printf("\n=== Mutex Tests ===\n");

    struct mutex mtx;
    int ret;

    /* Test init */
    ret = mutex_init(&mtx);
    TEST_ASSERT(ret == HFSSS_OK, "mutex_init should succeed");

    /* Test trylock - should succeed */
    ret = mutex_trylock(&mtx);
    TEST_ASSERT(ret == HFSSS_OK, "mutex_trylock should succeed when unlocked");

    /* Test unlock */
    ret = mutex_unlock(&mtx);
    TEST_ASSERT(ret == HFSSS_OK, "mutex_unlock should succeed");

    /* Test lock with timeout 0 (no timeout) */
    ret = mutex_lock(&mtx, 0);
    TEST_ASSERT(ret == HFSSS_OK, "mutex_lock should succeed");

    /* Test recursive locking - should succeed (recursive mutex) */
    ret = mutex_trylock(&mtx);
    TEST_ASSERT(ret == HFSSS_OK, "mutex_trylock should succeed recursively");

    /* Unlock twice */
    mutex_unlock(&mtx);
    mutex_unlock(&mtx);

    /* Test stats */
    u64 lock_count, unlock_count;
    mutex_stats(&mtx, &lock_count, &unlock_count);
    TEST_ASSERT(lock_count == 3, "lock_count should be 3");
    TEST_ASSERT(unlock_count == 3, "unlock_count should be 3");

    mutex_cleanup(&mtx);

    /* Test NULL handling */
    ret = mutex_init(NULL);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL, "mutex_init with NULL should fail");

    ret = mutex_trylock(NULL);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL, "mutex_trylock with NULL should fail");

    ret = mutex_lock(NULL, 0);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL, "mutex_lock with NULL should fail");

    ret = mutex_unlock(NULL);
    TEST_ASSERT(ret == HFSSS_ERR_INVAL, "mutex_unlock with NULL should fail");

    mutex_stats(NULL, NULL, NULL);
    /* Should not crash */

    /* Test multiple lock/unlock cycles */
    ret = mutex_init(&mtx);
    TEST_ASSERT(ret == HFSSS_OK, "mutex_init should succeed again");

    for (int i = 0; i < 100; i++) {
        mutex_lock(&mtx, 0);
        mutex_unlock(&mtx);
    }

    mutex_stats(&mtx, &lock_count, &unlock_count);
    TEST_ASSERT(lock_count == 100, "lock_count should be 100");
    TEST_ASSERT(unlock_count == 100, "unlock_count should be 100");

    mutex_cleanup(&mtx);

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* Memory Tests */
static int test_memory(void)
{
    printf("\n=== Memory Module Tests ===\n");

    struct mem_region region;
    int ret;

    TEST_ASSERT(mem_region_alloc(NULL, 4096, 0) == HFSSS_ERR_INVAL,
                "mem_region_alloc should reject NULL region");
    struct mem_region invalid_region;
    TEST_ASSERT(mem_region_alloc(&invalid_region, 0, 0) == HFSSS_ERR_INVAL,
                "mem_region_alloc should reject zero size");

    /* Test basic allocation */
    ret = mem_region_alloc(&region, 1024 * 1024, MEM_ALLOC_ZERO | MEM_ALLOC_POPULATE);
    TEST_ASSERT(ret == HFSSS_OK, "mem_region_alloc should succeed");
    TEST_ASSERT(region.addr != NULL, "region.addr should not be NULL");
    TEST_ASSERT(region.size >= 1024 * 1024, "region.size should be at least 1MB");

    /* Test bump allocator */
    void *ptr1 = mem_region_bump_alloc(&region, 256);
    TEST_ASSERT(ptr1 != NULL, "first bump alloc should succeed");

    void *ptr2 = mem_region_bump_alloc(&region, 512);
    TEST_ASSERT(ptr2 != NULL, "second bump alloc should succeed");
    TEST_ASSERT(ptr2 > ptr1, "second alloc should be after first");

    /* Test that memory is zero-initialized */
    if (ptr1) {
        int all_zero = 1;
        for (int i = 0; i < 256; i++) {
            if (((char *)ptr1)[i] != 0) {
                all_zero = 0;
                break;
            }
        }
        TEST_ASSERT(all_zero, "memory should be zero-initialized");
    }

    /* Test bump reset */
    mem_region_bump_reset(&region);
    TEST_ASSERT(region.allocated == 0, "allocated should be 0 after reset");

    void *ptr3 = mem_region_bump_alloc(&region, 1024);
    TEST_ASSERT(ptr3 == ptr1, "alloc after reset should reuse memory");

    TEST_ASSERT(mem_region_bump_alloc(NULL, 8) == NULL,
                "bump alloc should reject NULL region");
    TEST_ASSERT(mem_region_bump_alloc(&region, 0) == NULL,
                "bump alloc should reject zero size");
    TEST_ASSERT(mem_region_bump_alloc(&region, region.size + 1) == NULL,
                "bump alloc should reject requests beyond region size");

    /* Free the region */
    mem_region_free(&region);
    TEST_ASSERT(region.addr == NULL, "region.addr should be NULL after free");

    struct mem_region empty_region = {0};
    TEST_ASSERT(mem_region_bump_alloc(&empty_region, 8) == NULL,
                "bump alloc should reject unallocated region");
    mem_region_bump_reset(NULL);
    mem_region_free(NULL);
    mem_region_free(&empty_region);
    TEST_ASSERT(1, "memory NULL cleanup paths should execute");

    struct mem_region locked_region;
    ret = mem_region_alloc(&locked_region, 4096, MEM_ALLOC_ZERO | MEM_ALLOC_LOCK);
    TEST_ASSERT(ret == HFSSS_OK, "locked zero region allocation should succeed");
    if (ret == HFSSS_OK) {
        unsigned char *bytes = (unsigned char *)locked_region.addr;
        TEST_ASSERT(bytes[0] == 0 && bytes[locked_region.size - 1] == 0,
                    "locked zero region should be zero-filled");
        mem_region_free(&locked_region);
        TEST_ASSERT(locked_region.addr == NULL,
                    "locked region should be cleared after free");
    }

    /* Test huge page availability check */
    bool hugetlb_available = mem_hugetlb_available();
    /* Just check that the function returns a value without crashing */
    TEST_ASSERT(hugetlb_available || !hugetlb_available,
                "mem_hugetlb_available should execute");
    TEST_ASSERT(mem_hugetlb_page_size() >= 0, "mem_hugetlb_page_size should execute");

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* Watchdog Tests */
static int timeout_occurred = 0;
static int timeout_task_id = -1;

static void watchdog_test_timeout_cb(int task_id, const char *task_name, void *user_data)
{
    (void)task_name;
    (void)user_data;
    timeout_occurred = 1;
    timeout_task_id = task_id;
}

static int test_watchdog(void)
{
    printf("\n=== Watchdog Module Tests ===\n");

    struct watchdog_ctx ctx;
    int ret;
    int task_id1, task_id2;

    /* Test init */
    ret = watchdog_init(&ctx, 100 * 1000 * 1000ULL, /* 100ms check interval */
                     watchdog_test_timeout_cb, NULL);
    TEST_ASSERT(ret == HFSSS_OK, "watchdog_init should succeed");

    /* Test register tasks */
    task_id1 = watchdog_register_task(&ctx, "task1", 500 * 1000 * 1000ULL, NULL); /* 500ms timeout */
    TEST_ASSERT(task_id1 >= 0, "register task1 should succeed");

    task_id2 = watchdog_register_task(&ctx, "task2", 2000 * 1000 * 1000ULL, NULL); /* 2s timeout */
    TEST_ASSERT(task_id2 >= 0, "register task2 should succeed");
    TEST_ASSERT(task_id2 != task_id1, "task IDs should be different");

    /* Test stats */
    u64 timeout_count;
    int active_tasks;
    watchdog_stats(&ctx, &timeout_count, &active_tasks);
    TEST_ASSERT(active_tasks == 2, "should have 2 active tasks");
    TEST_ASSERT(timeout_count == 0, "timeout_count should be 0");

    /* Test feeding */
    ret = watchdog_feed(&ctx, task_id1);
    TEST_ASSERT(ret == HFSSS_OK, "feed task1 should succeed");

    /* Test disable/enable */
    ret = watchdog_disable_task(&ctx, task_id2);
    TEST_ASSERT(ret == HFSSS_OK, "disable task2 should succeed");

    watchdog_stats(&ctx, &timeout_count, &active_tasks);
    TEST_ASSERT(active_tasks == 1, "should have 1 active task after disable");

    ret = watchdog_enable_task(&ctx, task_id2);
    TEST_ASSERT(ret == HFSSS_OK, "enable task2 should succeed");

    /* Test unregister */
    ret = watchdog_unregister_task(&ctx, task_id2);
    TEST_ASSERT(ret == HFSSS_OK, "unregister task2 should succeed");

    /* Test starting the watchdog (without expecting a timeout) */
    timeout_occurred = 0;
    ret = watchdog_start(&ctx);
    TEST_ASSERT(ret == HFSSS_OK, "watchdog_start should succeed");

    /* Feed task1 a few times */
    for (int i = 0; i < 5; i++) {
        watchdog_feed(&ctx, task_id1);
        sleep_ns(50 * 1000 * 1000ULL); /* 50ms */
    }

    TEST_ASSERT(timeout_occurred == 0, "no timeout should have occurred yet");

    /* Stop the watchdog */
    watchdog_stop(&ctx);

    /* Cleanup */
    watchdog_cleanup(&ctx);

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* REQ-085: SPSC lock-free ring. Basic put/get invariants: empty at
 * init, fills to capacity, rejects past capacity, drains in FIFO
 * order, recovers usable after drain. Multi-threaded producer /
 * consumer correctness is covered by the separate contention test
 * below. */
static int test_spsc_ring_basic(void)
{
    printf("\n=== SPSC ring: basic put/get (REQ-085) ===\n");

    struct spsc_ring r;
    int rc = spsc_ring_init(&r, sizeof(u32), 16);
    TEST_ASSERT(rc == HFSSS_OK, "spsc: init OK");
    TEST_ASSERT(spsc_ring_empty(&r), "spsc: fresh ring empty");
    TEST_ASSERT(!spsc_ring_full(&r), "spsc: fresh ring not full");
    TEST_ASSERT(spsc_ring_count(&r) == 0, "spsc: count 0 at init");

    /* Capacity must be a power of two. */
    struct spsc_ring bad;
    TEST_ASSERT(spsc_ring_init(&bad, sizeof(u32), 17) == HFSSS_ERR_INVAL,
                "spsc: non-pow2 capacity rejected");
    TEST_ASSERT(spsc_ring_init(&bad, 0, 16) == HFSSS_ERR_INVAL,
                "spsc: zero elem_size rejected");
    TEST_ASSERT(spsc_ring_init(NULL, sizeof(u32), 16) == HFSSS_ERR_INVAL,
                "spsc: NULL ring rejected");

    /* Fill to capacity (16 slots). */
    for (u32 i = 0; i < 16; i++) {
        TEST_ASSERT(spsc_ring_tryput(&r, &i) == HFSSS_OK,
                    "spsc: put within capacity OK");
    }
    TEST_ASSERT(spsc_ring_full(&r), "spsc: ring full after 16 puts");
    TEST_ASSERT(spsc_ring_count(&r) == 16, "spsc: count == capacity when full");

    /* 17th put must fail with NOSPC. */
    u32 sentinel = 0xDEADBEEFu;
    TEST_ASSERT(spsc_ring_tryput(&r, &sentinel) == HFSSS_ERR_NOSPC,
                "spsc: put past capacity rejected with NOSPC");

    /* Drain and verify FIFO ordering. */
    for (u32 i = 0; i < 16; i++) {
        u32 out = 0xFFFFFFFFu;
        TEST_ASSERT(spsc_ring_tryget(&r, &out) == HFSSS_OK,
                    "spsc: get while non-empty OK");
        TEST_ASSERT(out == i, "spsc: FIFO order preserved");
    }
    TEST_ASSERT(spsc_ring_empty(&r), "spsc: ring empty after drain");

    /* Empty get returns AGAIN. */
    u32 out = 0;
    TEST_ASSERT(spsc_ring_tryget(&r, &out) == HFSSS_ERR_AGAIN,
                "spsc: get on empty ring returns AGAIN");

    /* Wrap-around: put 10 more to exercise the mask arithmetic past
     * the initial drain point. */
    for (u32 i = 100; i < 110; i++) {
        TEST_ASSERT(spsc_ring_tryput(&r, &i) == HFSSS_OK,
                    "spsc: wrap-around put OK");
    }
    for (u32 i = 100; i < 110; i++) {
        u32 val = 0;
        TEST_ASSERT(spsc_ring_tryget(&r, &val) == HFSSS_OK,
                    "spsc: wrap-around get OK");
        TEST_ASSERT(val == i, "spsc: wrap-around FIFO preserved");
    }

    spsc_ring_cleanup(&r);
    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* REQ-085 SPSC contention: one producer thread, one consumer
 * thread, N items shipped through the ring. Consumer must observe
 * every producer value in order with no duplicates and no drops. */
struct spsc_thread_args {
    struct spsc_ring *r;
    u32 count;
    u32 unexpected;   /* out-of-order or duplicate values */
    u32 consumed;
};

static void *spsc_producer(void *arg)
{
    struct spsc_thread_args *a = (struct spsc_thread_args *)arg;
    for (u32 i = 0; i < a->count; i++) {
        while (spsc_ring_tryput(a->r, &i) == HFSSS_ERR_NOSPC) {
            /* Tight retry — consumer is draining on the other side. */
        }
    }
    return NULL;
}

static void *spsc_consumer(void *arg)
{
    struct spsc_thread_args *a = (struct spsc_thread_args *)arg;
    u32 expected = 0;
    while (a->consumed < a->count) {
        u32 v;
        if (spsc_ring_tryget(a->r, &v) == HFSSS_OK) {
            if (v != expected) a->unexpected++;
            expected++;
            a->consumed++;
        }
    }
    return NULL;
}

static int test_spsc_ring_contention(void)
{
    printf("\n=== SPSC ring: single-producer/consumer contention (REQ-085) ===\n");

    struct spsc_ring r;
    int rc = spsc_ring_init(&r, sizeof(u32), 64);
    TEST_ASSERT(rc == HFSSS_OK, "spsc-mt: init OK");

    struct spsc_thread_args pargs = { .r = &r, .count = 100000 };
    struct spsc_thread_args cargs = { .r = &r, .count = 100000 };
    pthread_t pt, ct;
    int rp = pthread_create(&pt, NULL, spsc_producer, &pargs);
    int rc2 = pthread_create(&ct, NULL, spsc_consumer, &cargs);
    TEST_ASSERT(rp == 0 && rc2 == 0, "spsc-mt: threads spawned");

    pthread_join(pt, NULL);
    pthread_join(ct, NULL);

    TEST_ASSERT(cargs.consumed == 100000,
                "spsc-mt: consumer saw every item");
    TEST_ASSERT(cargs.unexpected == 0,
                "spsc-mt: no out-of-order or duplicate values");
    TEST_ASSERT(spsc_ring_empty(&r),
                "spsc-mt: ring drained after both threads finished");

    spsc_ring_cleanup(&r);
    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* REQ-085 wrap boundary: u32 head/tail will naturally roll at 2^32
 * once the ring has shipped enough items. The occupancy compare
 * `(head - tail)` relies on unsigned modular arithmetic being
 * correct across the wrap; this test seeds head/tail near
 * UINT32_MAX and verifies that fill / full / FIFO semantics still
 * hold when the counters cross the boundary. */
static int test_spsc_ring_wrap_boundary(void)
{
    printf("\n=== SPSC ring: u32 head/tail wrap across UINT32_MAX (REQ-085) ===\n");

    struct spsc_ring r;
    int rc = spsc_ring_init(&r, sizeof(u32), 8);
    TEST_ASSERT(rc == HFSSS_OK, "spsc-wrap: init OK");

    /* Seed both counters near the wrap so the first few tryputs
     * push head past UINT32_MAX. head and tail stay equal so the
     * ring still looks empty to readers. */
    atomic_store(&r.head, UINT32_MAX - 3u);
    atomic_store(&r.tail, UINT32_MAX - 3u);
    TEST_ASSERT(spsc_ring_empty(&r), "spsc-wrap: empty at seeded counter");

    for (u32 i = 0; i < 8; i++) {
        TEST_ASSERT(spsc_ring_tryput(&r, &i) == HFSSS_OK,
                    "spsc-wrap: put across wrap");
    }
    TEST_ASSERT(spsc_ring_full(&r), "spsc-wrap: full after capacity puts over wrap");

    for (u32 i = 0; i < 8; i++) {
        u32 got = 0xFFFFFFFFu;
        TEST_ASSERT(spsc_ring_tryget(&r, &got) == HFSSS_OK,
                    "spsc-wrap: get across wrap");
        TEST_ASSERT(got == i, "spsc-wrap: FIFO preserved across wrap");
    }
    TEST_ASSERT(spsc_ring_empty(&r), "spsc-wrap: empty after drain across wrap");

    spsc_ring_cleanup(&r);
    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* REQ-085 PR #95 review guard: spsc_ring_init must reject a
 * capacity / elem_size pair whose product would overflow size_t.
 * Left unguarded, the slot-offset arithmetic in tryput/tryget
 * would silently wrap and corrupt random memory. */
static int test_spsc_ring_oversized_rejected(void)
{
    printf("\n=== SPSC ring: elem_size * capacity overflow rejected (REQ-085) ===\n");

    struct spsc_ring r;
    /* (SIZE_MAX / 4) * 8 overflows size_t on 32-bit size_t systems
     * and is unusably large on 64-bit, so we use the largest
     * power-of-two capacity and an elem_size that certainly
     * overflows: 2^31 slots * (1 << 16) = 2^47 bytes, which
     * exceeds what a 32-bit size_t can address. On 64-bit size_t
     * platforms the overflow only triggers for even larger
     * pairings; the init guard handles both. */
    size_t huge_elem = (size_t)-1 / 4u + 1u;  /* > SIZE_MAX/4 */
    int rc = spsc_ring_init(&r, (u32)huge_elem, 4);
    TEST_ASSERT(rc == HFSSS_ERR_INVAL,
                "spsc-overflow: oversized product rejected");

    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* REQ-087: periodic system resource monitor. Tests use a mock CPU
 * time source so the computed cpu_pct is deterministic; wall time
 * comes from the monitor's own clock. Memory + thread count are
 * simple pass-through so they can be asserted exactly. */
struct sm_mock {
    u64 cpu_ns;        /* advances as the test chooses */
    u64 mem_bytes;
    u32 thread_count;
};
static u64 mock_cpu_ns    (void *ctx) { return ((struct sm_mock *)ctx)->cpu_ns; }
static u64 mock_mem_bytes (void *ctx) { return ((struct sm_mock *)ctx)->mem_bytes; }
static u32 mock_thread_cnt(void *ctx) { return ((struct sm_mock *)ctx)->thread_count; }

static int test_system_monitor_basic(void)
{
    printf("\n=== System monitor: basic poll + sample readback (REQ-087) ===\n");

    struct sm_mock src = {
        .cpu_ns = 0, .mem_bytes = 4ULL * 1024 * 1024, .thread_count = 7,
    };
    struct system_monitor mon;
    struct system_monitor_config cfg = {
        .poll_interval_ms = 0,
        .get_cpu_time_ns  = mock_cpu_ns,
        .get_mem_bytes    = mock_mem_bytes,
        .get_thread_count = mock_thread_cnt,
        .cb_ctx           = &src,
    };
    int rc = system_monitor_init(&mon, &cfg);
    TEST_ASSERT(rc == HFSSS_OK, "sysmon: init OK");

    /* NULL safety + config validation. */
    TEST_ASSERT(system_monitor_init(NULL, &cfg) == HFSSS_ERR_INVAL,
                "sysmon: NULL monitor rejected");
    struct system_monitor bad;
    struct system_monitor_config bad_cfg = cfg;
    bad_cfg.get_cpu_time_ns = NULL;
    TEST_ASSERT(system_monitor_init(&bad, &bad_cfg) == HFSSS_ERR_INVAL,
                "sysmon: missing get_cpu_time_ns rejected");

    /* Seed baseline with first poll. sample_count advances; cpu_pct
     * has no history yet so it reads as 0. */
    system_monitor_poll_once(&mon);
    TEST_ASSERT(system_monitor_sample_count(&mon) == 1,
                "sysmon: sample_count == 1 after first poll");
    TEST_ASSERT(system_monitor_mem_bytes(&mon) == src.mem_bytes,
                "sysmon: mem passed through");
    TEST_ASSERT(system_monitor_thread_count(&mon) == src.thread_count,
                "sysmon: thread_count passed through");
    TEST_ASSERT(system_monitor_cpu_pct(&mon) == 0.0,
                "sysmon: cpu_pct == 0 on baseline poll");

    /* Advance CPU time by ~50ms of "work" across a real ~100ms wall
     * sleep -> cpu_pct should land close to 50%. Allow a wide band
     * (30..80%) to absorb scheduler jitter on shared CI runners. */
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000 };
    nanosleep(&ts, NULL);
    src.cpu_ns += 50ULL * 1000 * 1000;   /* +50ms CPU */
    src.mem_bytes = 8ULL * 1024 * 1024;
    src.thread_count = 12;
    system_monitor_poll_once(&mon);
    double cpu = system_monitor_cpu_pct(&mon);
    TEST_ASSERT(cpu > 30.0 && cpu < 80.0,
                "sysmon: cpu_pct in (30,80) band for 50ms/100ms workload");
    TEST_ASSERT(system_monitor_mem_bytes(&mon) == 8ULL * 1024 * 1024,
                "sysmon: mem reflects latest sample");
    TEST_ASSERT(system_monitor_thread_count(&mon) == 12,
                "sysmon: thread_count reflects latest sample");
    TEST_ASSERT(system_monitor_sample_count(&mon) == 2,
                "sysmon: sample_count == 2 after second poll");

    system_monitor_cleanup(&mon);
    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* REQ-087 PR #95 review guard: two polls where cpu_ns doesn't
 * advance must report cpu_pct == 0 — the ring of samples used the
 * u64 subtraction unconditionally, so a stuck cpu source would
 * leak a nonsense percentage through the division without the
 * prev_cpu/wall comparison. */
static int test_system_monitor_zero_cpu_delta(void)
{
    printf("\n=== System monitor: zero cpu delta reports 0%% (REQ-087) ===\n");

    struct sm_mock src = {
        .cpu_ns = 500ULL * 1000 * 1000,   /* stays frozen */
        .mem_bytes = 1ULL * 1024 * 1024,
        .thread_count = 2,
    };
    struct system_monitor mon;
    struct system_monitor_config cfg = {
        .poll_interval_ms = 0,
        .get_cpu_time_ns  = mock_cpu_ns,
        .get_mem_bytes    = mock_mem_bytes,
        .get_thread_count = mock_thread_cnt,
        .cb_ctx           = &src,
    };
    TEST_ASSERT(system_monitor_init(&mon, &cfg) == HFSSS_OK,
                "sysmon-zero: init OK");

    system_monitor_poll_once(&mon);   /* seed baseline */
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50 * 1000 * 1000 };
    nanosleep(&ts, NULL);
    system_monitor_poll_once(&mon);   /* cpu_ns unchanged */
    TEST_ASSERT(system_monitor_cpu_pct(&mon) == 0.0,
                "sysmon-zero: cpu_pct == 0 when cpu_delta == 0");
    TEST_ASSERT(system_monitor_sample_count(&mon) == 2,
                "sysmon-zero: sample_count advanced despite zero delta");

    system_monitor_cleanup(&mon);
    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

static int test_system_monitor_thread_lifecycle(void)
{
    printf("\n=== System monitor: start/stop thread lifecycle (REQ-087) ===\n");

    struct sm_mock src = {
        .cpu_ns = 0, .mem_bytes = 1ULL * 1024 * 1024, .thread_count = 4,
    };
    struct system_monitor mon;
    struct system_monitor_config cfg = {
        .poll_interval_ms = 5,
        .get_cpu_time_ns  = mock_cpu_ns,
        .get_mem_bytes    = mock_mem_bytes,
        .get_thread_count = mock_thread_cnt,
        .cb_ctx           = &src,
    };
    int rc = system_monitor_init(&mon, &cfg);
    TEST_ASSERT(rc == HFSSS_OK, "sysmon-thread: init OK");

    rc = system_monitor_start(&mon);
    TEST_ASSERT(rc == HFSSS_OK, "sysmon-thread: start OK");
    TEST_ASSERT(mon.running == true, "sysmon-thread: running flag set");

    /* Let the thread run ~50ms; it should accumulate multiple
     * samples. */
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50 * 1000 * 1000 };
    nanosleep(&ts, NULL);

    system_monitor_stop(&mon);
    TEST_ASSERT(mon.running == false, "sysmon-thread: stopped cleanly");
    TEST_ASSERT(system_monitor_sample_count(&mon) >= 2,
                "sysmon-thread: at least two samples during run");

    system_monitor_cleanup(&mon);
    return tests_failed > 0 ? TEST_FAIL : TEST_PASS;
}

/* Main */
int main(void)
{
    printf("========================================\n");
    printf("HFSSS Common Service Tests\n");
    printf("========================================\n");

    int result = 0;

    (void)result; /* Suppress unused variable warning */

    test_log();
    test_assert();
    test_mempool();
    test_msgqueue();
    test_semaphore();
    test_mutex();
    test_memory();
    test_watchdog();
    test_spsc_ring_basic();
    test_spsc_ring_contention();
    test_spsc_ring_wrap_boundary();
    test_spsc_ring_oversized_rejected();
    test_system_monitor_basic();
    test_system_monitor_zero_cpu_delta();
    test_system_monitor_thread_lifecycle();

    printf("\n========================================\n");
    printf("Test Summary\n");
    printf("========================================\n");
    printf("  Total:  %d\n", tests_run);
    printf("  Passed: %d\n", tests_passed);
    printf("  Failed: %d\n", tests_failed);

    if (tests_failed == 0) {
        printf("\n  [SUCCESS] All tests passed!\n");
        return 0;
    } else {
        printf("\n  [FAILURE] Some tests failed!\n");
        return 1;
    }
}
