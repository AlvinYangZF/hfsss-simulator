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

struct hold_ctx {
    pthread_mutex_t lock;
    pthread_cond_t cv;
    bool release;
    _Atomic int started;
    _Atomic int completed;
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

static void hold_ctx_init(struct hold_ctx *ctx)
{
    pthread_mutex_init(&ctx->lock, NULL);
    pthread_cond_init(&ctx->cv, NULL);
    ctx->release = false;
    atomic_store(&ctx->started, 0);
    atomic_store(&ctx->completed, 0);
}

static void hold_ctx_release(struct hold_ctx *ctx)
{
    pthread_mutex_lock(&ctx->lock);
    ctx->release = true;
    pthread_cond_broadcast(&ctx->cv);
    pthread_mutex_unlock(&ctx->lock);
}

static void hold_ctx_cleanup(struct hold_ctx *ctx)
{
    pthread_cond_destroy(&ctx->cv);
    pthread_mutex_destroy(&ctx->lock);
}

static void hold_complete(struct ftl_backend_op *op, int status)
{
    struct hold_ctx *ctx = (struct hold_ctx *)op->opaque;

    (void)status;
    atomic_fetch_add(&ctx->started, 1);
    pthread_mutex_lock(&ctx->lock);
    while (!ctx->release) {
        pthread_cond_wait(&ctx->cv, &ctx->lock);
    }
    pthread_mutex_unlock(&ctx->lock);
    atomic_fetch_add(&ctx->completed, 1);
}

static void count_complete(struct ftl_backend_op *op, int status)
{
    _Atomic int *count = (_Atomic int *)op->opaque;

    if (status == HFSSS_OK) {
        atomic_fetch_add(count, 1);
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

static void test_invalid_inputs_and_group_lifecycle(void)
{
    struct ftl_config cfg = make_cfg(1);
    struct ftl_backend_sched sched;
    struct ftl_backend_group group;
    struct ftl_backend_group empty_group;
    struct ftl_backend_op op;
    int rc;

    printf("\n=== backend_sched: invalid inputs and group lifecycle ===\n");

    memset(&empty_group, 0, sizeof(empty_group));
    memset(&op, 0, sizeof(op));
    backend_sched_cleanup(NULL);
    backend_sched_group_cleanup(NULL);
    backend_sched_group_cleanup(&empty_group);
    backend_sched_wait_group(NULL);
    backend_sched_wait_group(&empty_group);
    TEST_ASSERT(backend_sched_group_init(NULL) == HFSSS_ERR_INVAL,
                "group init rejects NULL");
    rc = backend_sched_group_init(&group);
    TEST_ASSERT(rc == HFSSS_OK, "group init succeeds");
    TEST_ASSERT(group.initialized, "group is marked initialized");
    backend_sched_wait_group(&group);
    backend_sched_group_cleanup(&group);
    TEST_ASSERT(!group.initialized, "group cleanup clears initialization");

    TEST_ASSERT(backend_sched_init(NULL, &cfg) == HFSSS_ERR_INVAL,
                "scheduler init rejects NULL scheduler");
    TEST_ASSERT(backend_sched_init(&sched, NULL) == HFSSS_ERR_INVAL,
                "scheduler init rejects NULL config");
    cfg.channel_count = 0;
    TEST_ASSERT(backend_sched_init(&sched, &cfg) == HFSSS_ERR_INVAL,
                "scheduler init rejects zero channels");

    TEST_ASSERT(backend_sched_submit(NULL, &op) == HFSSS_ERR_INVAL,
                "submit rejects NULL scheduler");
    memset(&sched, 0, sizeof(sched));
    TEST_ASSERT(backend_sched_submit(&sched, &op) == HFSSS_ERR_INVAL,
                "submit rejects uninitialized scheduler");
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

static void test_admission_limits_and_group_wait(void)
{
    struct ftl_config cfg = make_cfg(1);
    struct ftl_backend_sched sched;
    struct ftl_backend_group group;
    struct hold_ctx hold;
    struct ftl_backend_op ops[5];
    u32 i;
    int rc;

    printf("\n=== backend_sched: admission limits and group wait ===\n");

    hold_ctx_init(&hold);
    memset(ops, 0, sizeof(ops));
    rc = backend_sched_init(&sched, &cfg);
    TEST_ASSERT(rc == HFSSS_OK, "backend scheduler initializes");
    rc = backend_sched_group_init(&group);
    TEST_ASSERT(rc == HFSSS_OK, "group init succeeds");

    for (i = 0; i < sched.max_backend_ops_inflight; i++) {
        ops[i].type = FTL_BACKEND_PROGRAM;
        ops[i].priority = FTL_BACKEND_HOST_WRITE;
        ops[i].ppn = make_ppn(0, i % cfg.dies_per_chip);
        ops[i].complete = hold_complete;
        ops[i].opaque = &hold;
        ops[i].group = &group;
        TEST_ASSERT(backend_sched_submit(&sched, &ops[i]) == HFSSS_OK,
                    "submit admitted operation");
    }

    ops[4].type = FTL_BACKEND_PROGRAM;
    ops[4].priority = FTL_BACKEND_HOST_WRITE;
    ops[4].ppn = make_ppn(0, 0);
    TEST_ASSERT(wait_atomic_eq(&hold.started, 1, 1000),
                "first admitted operation is running");
    TEST_ASSERT(backend_sched_submit(&sched, &ops[4]) == HFSSS_ERR_BUSY,
                "backend inflight cap rejects extra operation");
    TEST_ASSERT(group.pending == sched.max_backend_ops_inflight,
                "group tracks admitted operations only");

    hold_ctx_release(&hold);
    backend_sched_wait_group(&group);
    TEST_ASSERT(atomic_load(&hold.completed) == (int)sched.max_backend_ops_inflight,
                "wait group observes every admitted completion");
    TEST_ASSERT(group.pending == 0, "group pending drains to zero");
    TEST_ASSERT(group.status == HFSSS_OK, "group status remains OK");
    TEST_ASSERT(ops[0].sequence == 1 && ops[3].sequence == 4,
                "sequence numbers advance in submit order");

    backend_sched_group_cleanup(&group);
    backend_sched_cleanup(&sched);
    hold_ctx_cleanup(&hold);
}

static void test_gc_erase_limit(void)
{
    struct ftl_config cfg = make_cfg(1);
    struct ftl_backend_sched sched;
    struct ftl_backend_group group;
    struct hold_ctx hold;
    struct ftl_backend_op first;
    struct ftl_backend_op second;
    int rc;

    printf("\n=== backend_sched: GC erase admission limit ===\n");

    hold_ctx_init(&hold);
    memset(&first, 0, sizeof(first));
    memset(&second, 0, sizeof(second));
    rc = backend_sched_init(&sched, &cfg);
    TEST_ASSERT(rc == HFSSS_OK, "backend scheduler initializes");
    rc = backend_sched_group_init(&group);
    TEST_ASSERT(rc == HFSSS_OK, "group init succeeds");

    first.type = FTL_BACKEND_ERASE;
    first.priority = FTL_BACKEND_GC_ERASE;
    first.ppn = make_ppn(0, 0);
    first.complete = hold_complete;
    first.opaque = &hold;
    first.group = &group;
    TEST_ASSERT(backend_sched_submit(&sched, &first) == HFSSS_OK,
                "first GC erase is admitted");
    TEST_ASSERT(wait_atomic_eq(&hold.started, 1, 1000),
                "first GC erase is running");

    second.type = FTL_BACKEND_ERASE;
    second.priority = FTL_BACKEND_GC_ERASE;
    second.ppn = make_ppn(0, 1);
    TEST_ASSERT(backend_sched_submit(&sched, &second) == HFSSS_ERR_BUSY,
                "GC erase cap rejects second erase");
    TEST_ASSERT(sched.gc_ops_inflight == 1, "GC op inflight counter is charged");
    TEST_ASSERT(sched.gc_erase_inflight == 1, "GC erase inflight counter is charged");

    hold_ctx_release(&hold);
    backend_sched_wait_group(&group);
    TEST_ASSERT(sched.gc_ops_inflight == 0, "GC op inflight counter drains");
    TEST_ASSERT(sched.gc_erase_inflight == 0, "GC erase inflight counter drains");

    backend_sched_group_cleanup(&group);
    backend_sched_cleanup(&sched);
    hold_ctx_cleanup(&hold);
}

static void test_worker_stop_rejects_submit_and_updates_group(void)
{
    struct ftl_config cfg = make_cfg(1);
    struct ftl_backend_sched sched;
    struct ftl_backend_group group;
    struct ftl_backend_op op;
    _Atomic int completed;
    int rc;

    printf("\n=== backend_sched: stopped worker submit rejection ===\n");

    memset(&op, 0, sizeof(op));
    atomic_store(&completed, 0);
    rc = backend_sched_init(&sched, &cfg);
    TEST_ASSERT(rc == HFSSS_OK, "backend scheduler initializes");
    rc = backend_sched_group_init(&group);
    TEST_ASSERT(rc == HFSSS_OK, "group init succeeds");

    pthread_mutex_lock(&sched.channels[0].lock);
    sched.channels[0].stop = true;
    pthread_mutex_unlock(&sched.channels[0].lock);

    op.type = FTL_BACKEND_READ;
    op.priority = FTL_BACKEND_HOST_READ;
    op.ppn = make_ppn(0, 0);
    op.complete = count_complete;
    op.opaque = &completed;
    op.group = &group;
    TEST_ASSERT(backend_sched_submit(&sched, &op) == HFSSS_ERR_BUSY,
                "submit to stopped worker returns BUSY");
    backend_sched_wait_group(&group);
    TEST_ASSERT(group.pending == 0, "group drains after stopped-worker rejection");
    TEST_ASSERT(group.status == HFSSS_ERR_BUSY,
                "group records stopped-worker rejection status");
    TEST_ASSERT(atomic_load(&completed) == 0,
                "completion callback was not called for stopped-worker rejection");

    backend_sched_group_cleanup(&group);
    backend_sched_cleanup(&sched);
}

int main(void)
{
    printf("Backend scheduler tests\n");
    printf("=======================\n");

    test_scheduler_defaults();
    test_invalid_inputs_and_group_lifecycle();
    test_cross_channel_callbacks_run_concurrently();
    test_same_channel_fifo_order();
    test_admission_limits_and_group_wait();
    test_gc_erase_limit();
    test_worker_stop_rejects_submit_and_updates_group();

    printf("\n========================================\n");
    printf("Tests run: %d, Passed: %d, Failed: %d\n",
           tests_run, tests_passed, tests_failed);
    printf("========================================\n");

    return tests_failed == 0 ? 0 : 1;
}
