#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "common/common.h"
#include "ftl/backend_sched.h"
#include "ftl/ftl.h"

static int tests_run;
static int tests_passed;
static int tests_failed;

#define TEST_ASSERT(cond, msg)                          \
    do {                                                \
        tests_run++;                                    \
        if (cond) {                                     \
            tests_passed++;                             \
            printf("  [PASS] %s\n", msg);              \
        } else {                                        \
            tests_failed++;                             \
            printf("  [FAIL] %s\n", msg);              \
        }                                               \
    } while (0)

struct test_barrier {
    pthread_mutex_t lock;
    pthread_cond_t cv;
    int arrived;
    int target;
    bool released;
};

struct concurrent_ctx {
    struct test_barrier *barrier;
    _Atomic int *completed;
    pthread_t *threads;
    int index;
};

struct order_ctx {
    _Atomic int *next_order;
    int *orders;
    int index;
};

static struct ftl_config make_cfg(u32 channels)
{
    struct ftl_config cfg;

    memset(&cfg, 0, sizeof(cfg));
    cfg.total_lbas = 1024;
    cfg.page_size = 4096;
    cfg.pages_per_block = 8;
    cfg.blocks_per_plane = 8;
    cfg.planes_per_die = 2;
    cfg.dies_per_chip = 2;
    cfg.chips_per_channel = 1;
    cfg.channel_count = channels;
    cfg.op_ratio = 20;
    cfg.gc_policy = GC_POLICY_GREEDY;
    return cfg;
}

static void barrier_init(struct test_barrier *barrier, int target)
{
    pthread_mutex_init(&barrier->lock, NULL);
    pthread_cond_init(&barrier->cv, NULL);
    barrier->arrived = 0;
    barrier->target = target;
    barrier->released = false;
}

static void barrier_cleanup(struct test_barrier *barrier)
{
    pthread_cond_destroy(&barrier->cv);
    pthread_mutex_destroy(&barrier->lock);
}

static bool barrier_wait_ms(struct test_barrier *barrier, long timeout_ms)
{
    struct timespec ts;
    bool released;

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (timeout_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&barrier->lock);
    barrier->arrived++;
    if (barrier->arrived >= barrier->target) {
        barrier->released = true;
        pthread_cond_broadcast(&barrier->cv);
    }
    while (!barrier->released) {
        int rc = pthread_cond_timedwait(&barrier->cv, &barrier->lock, &ts);
        if (rc != 0) {
            break;
        }
    }
    released = barrier->released;
    pthread_mutex_unlock(&barrier->lock);
    return released;
}

static bool wait_atomic_eq(_Atomic int *value, int expected, long timeout_ms)
{
    struct timespec ts = {0, 1000000L};
    long waited = 0;

    while (atomic_load(value) != expected && waited < timeout_ms) {
        nanosleep(&ts, NULL);
        waited++;
    }
    return atomic_load(value) == expected;
}

static union ppn make_ppn(u32 channel, u32 die)
{
    union ppn ppn;

    ppn.raw = 0;
    ppn.bits.channel = channel;
    ppn.bits.chip = 0;
    ppn.bits.die = die;
    ppn.bits.plane = 0;
    ppn.bits.block = 0;
    ppn.bits.page = 0;
    return ppn;
}

static void concurrent_complete(struct ftl_backend_op *op, int status)
{
    struct concurrent_ctx *ctx = (struct concurrent_ctx *)op->opaque;

    if (status == HFSSS_OK && barrier_wait_ms(ctx->barrier, 1000)) {
        ctx->threads[ctx->index] = pthread_self();
        atomic_fetch_add(ctx->completed, 1);
    }
}

static void order_complete(struct ftl_backend_op *op, int status)
{
    struct order_ctx *ctx = (struct order_ctx *)op->opaque;

    if (status == HFSSS_OK) {
        ctx->orders[ctx->index] = atomic_fetch_add(ctx->next_order, 1) + 1;
    }
}

static void test_scheduler_defaults(void)
{
    struct ftl_config cfg = make_cfg(16);
    struct ftl_backend_sched sched;
    int rc;

    printf("\n=== backend_sched: 16-channel defaults ===\n");

    rc = backend_sched_init(&sched, &cfg);
    TEST_ASSERT(rc == HFSSS_OK, "backend scheduler initializes");
    TEST_ASSERT(sched.channel_count == 16, "scheduler records 16 channels");
    TEST_ASSERT(sched.channel_thread_count == 16, "scheduler creates one worker per channel");
    TEST_ASSERT(sched.max_backend_ops_inflight == 64,
                "default backend inflight follows geometry");
    TEST_ASSERT(sched.max_gc_ops_inflight == 16,
                "default GC inflight is one quarter of backend inflight");
    TEST_ASSERT(sched.max_gc_erase_inflight == 16,
                "default erase inflight matches channel count");
    TEST_ASSERT(sched.max_erase_per_channel == 1,
                "default erase admission is one per channel");
    TEST_ASSERT(sched.max_ops_per_die == 1,
                "default die admission is one operation per die");

    backend_sched_cleanup(&sched);
}

static void test_cross_channel_callbacks_run_concurrently(void)
{
    struct ftl_config cfg = make_cfg(2);
    struct ftl_backend_sched sched;
    struct test_barrier barrier;
    _Atomic int completed;
    pthread_t threads[2];
    struct concurrent_ctx ctx[2];
    struct ftl_backend_op ops[2];
    int rc;

    printf("\n=== backend_sched: cross-channel callbacks run concurrently ===\n");

    atomic_store(&completed, 0);
    memset(threads, 0, sizeof(threads));
    memset(ops, 0, sizeof(ops));
    barrier_init(&barrier, 2);

    rc = backend_sched_init(&sched, &cfg);
    TEST_ASSERT(rc == HFSSS_OK, "backend scheduler initializes");

    for (int i = 0; i < 2; i++) {
        ctx[i].barrier = &barrier;
        ctx[i].completed = &completed;
        ctx[i].threads = threads;
        ctx[i].index = i;

        ops[i].type = FTL_BACKEND_READ;
        ops[i].priority = FTL_BACKEND_HOST_READ;
        ops[i].ppn = make_ppn((u32)i, 0);
        ops[i].complete = concurrent_complete;
        ops[i].opaque = &ctx[i];
        TEST_ASSERT(backend_sched_submit(&sched, &ops[i]) == HFSSS_OK,
                    "submit cross-channel operation");
    }

    TEST_ASSERT(wait_atomic_eq(&completed, 2, 1500),
                "both cross-channel callbacks complete");
    TEST_ASSERT(!pthread_equal(threads[0], threads[1]),
                "callbacks ran on different channel worker threads");

    backend_sched_cleanup(&sched);
    barrier_cleanup(&barrier);
}

static void test_same_channel_fifo_order(void)
{
    struct ftl_config cfg = make_cfg(2);
    struct ftl_backend_sched sched;
    _Atomic int next_order;
    int orders[2] = {0, 0};
    struct order_ctx ctx[2];
    struct ftl_backend_op ops[2];
    int rc;

    printf("\n=== backend_sched: same-channel FIFO order ===\n");

    atomic_store(&next_order, 0);
    memset(ops, 0, sizeof(ops));

    rc = backend_sched_init(&sched, &cfg);
    TEST_ASSERT(rc == HFSSS_OK, "backend scheduler initializes");

    for (int i = 0; i < 2; i++) {
        ctx[i].next_order = &next_order;
        ctx[i].orders = orders;
        ctx[i].index = i;

        ops[i].type = FTL_BACKEND_PROGRAM;
        ops[i].priority = FTL_BACKEND_HOST_WRITE;
        ops[i].ppn = make_ppn(0, 0);
        ops[i].complete = order_complete;
        ops[i].opaque = &ctx[i];
        TEST_ASSERT(backend_sched_submit(&sched, &ops[i]) == HFSSS_OK,
                    "submit same-channel operation");
    }

    TEST_ASSERT(wait_atomic_eq(&next_order, 2, 1000),
                "both same-channel operations complete");
    TEST_ASSERT(orders[0] == 1, "first same-channel op completes first");
    TEST_ASSERT(orders[1] == 2, "second same-channel op completes second");

    backend_sched_cleanup(&sched);
}

int main(void)
{
    printf("Backend scheduler tests\n");
    printf("=======================\n");

    test_scheduler_defaults();
    test_cross_channel_callbacks_run_concurrently();
    test_same_channel_fifo_order();

    printf("\n========================================\n");
    printf("Tests run: %d, Passed: %d, Failed: %d\n",
           tests_run, tests_passed, tests_failed);
    printf("========================================\n");

    return tests_failed == 0 ? 0 : 1;
}
