#include "ftl/backend_sched.h"

#include <stdlib.h>
#include <string.h>

#include "ftl/ftl.h"

static bool backend_sched_is_gc_op(const struct ftl_backend_op *op)
{
    return op->priority == FTL_BACKEND_GC_RELOCATE_READ ||
           op->priority == FTL_BACKEND_GC_RELOCATE_WRITE ||
           op->priority == FTL_BACKEND_GC_ERASE;
}

static bool backend_sched_is_gc_erase(const struct ftl_backend_op *op)
{
    return op->type == FTL_BACKEND_ERASE &&
           op->priority == FTL_BACKEND_GC_ERASE;
}

static u32 backend_sched_max_u32(u32 a, u32 b)
{
    return a > b ? a : b;
}

static void backend_queue_push(struct ftl_backend_queue *queue,
                               struct ftl_backend_op *op)
{
    op->next = NULL;
    if (!queue->head) {
        queue->head = op;
        queue->tail = op;
        return;
    }

    queue->tail->next = op;
    queue->tail = op;
}

static struct ftl_backend_op *backend_queue_pop(struct ftl_backend_queue *queue)
{
    struct ftl_backend_op *op = queue->head;

    if (!op) {
        return NULL;
    }

    queue->head = op->next;
    if (!queue->head) {
        queue->tail = NULL;
    }
    op->next = NULL;
    return op;
}

static bool backend_worker_has_work(struct ftl_channel_worker *worker)
{
    u32 prio;

    for (prio = 0; prio < FTL_BACKEND_PRIORITY_COUNT; prio++) {
        if (worker->queues[prio].head) {
            return true;
        }
    }

    return false;
}

static struct ftl_backend_op *backend_worker_pop_next(struct ftl_channel_worker *worker)
{
    u32 prio;

    for (prio = 0; prio < FTL_BACKEND_PRIORITY_COUNT; prio++) {
        if (worker->queues[prio].head) {
            return backend_queue_pop(&worker->queues[prio]);
        }
    }

    return NULL;
}

static void backend_group_add(struct ftl_backend_group *group)
{
    if (!group || !group->initialized) {
        return;
    }

    pthread_mutex_lock(&group->lock);
    group->pending++;
    pthread_mutex_unlock(&group->lock);
}

static void backend_group_done(struct ftl_backend_group *group, int status)
{
    if (!group || !group->initialized) {
        return;
    }

    pthread_mutex_lock(&group->lock);
    if (status != HFSSS_OK && group->status == HFSSS_OK) {
        group->status = status;
    }
    if (group->pending > 0) {
        group->pending--;
    }
    if (group->pending == 0) {
        pthread_cond_broadcast(&group->cv);
    }
    pthread_mutex_unlock(&group->lock);
}

static void backend_sched_finish(struct ftl_backend_sched *sched,
                                 struct ftl_backend_op *op,
                                 int status)
{
    pthread_mutex_lock(&sched->lock);
    if (sched->backend_ops_inflight > 0) {
        sched->backend_ops_inflight--;
    }
    if (backend_sched_is_gc_op(op) && sched->gc_ops_inflight > 0) {
        sched->gc_ops_inflight--;
    }
    if (backend_sched_is_gc_erase(op) && sched->gc_erase_inflight > 0) {
        sched->gc_erase_inflight--;
    }
    pthread_mutex_unlock(&sched->lock);

    backend_group_done(op->group, status);
}

static void *backend_worker_loop(void *arg)
{
    struct ftl_channel_worker *worker = (struct ftl_channel_worker *)arg;
    struct ftl_backend_sched *sched = worker->owner;

    for (;;) {
        struct ftl_backend_op *op;
        int status = HFSSS_OK;

        pthread_mutex_lock(&worker->lock);
        while (!worker->stop && !backend_worker_has_work(worker)) {
            pthread_cond_wait(&worker->cv, &worker->lock);
        }
        if (worker->stop && !backend_worker_has_work(worker)) {
            pthread_mutex_unlock(&worker->lock);
            break;
        }
        op = backend_worker_pop_next(worker);
        pthread_mutex_unlock(&worker->lock);

        if (!op) {
            continue;
        }

        if (op->ppn.bits.channel != worker->channel) {
            status = HFSSS_ERR_INVAL;
        }

        if (op->complete) {
            op->complete(op, status);
        }

        backend_sched_finish(sched, op, status);
    }

    return NULL;
}

int backend_sched_group_init(struct ftl_backend_group *group)
{
    int rc;

    if (!group) {
        return HFSSS_ERR_INVAL;
    }

    memset(group, 0, sizeof(*group));
    rc = pthread_mutex_init(&group->lock, NULL);
    if (rc != 0) {
        return HFSSS_ERR_NOMEM;
    }
    rc = pthread_cond_init(&group->cv, NULL);
    if (rc != 0) {
        pthread_mutex_destroy(&group->lock);
        memset(group, 0, sizeof(*group));
        return HFSSS_ERR_NOMEM;
    }
    group->status = HFSSS_OK;
    group->initialized = true;
    return HFSSS_OK;
}

void backend_sched_group_cleanup(struct ftl_backend_group *group)
{
    if (!group || !group->initialized) {
        return;
    }

    pthread_cond_destroy(&group->cv);
    pthread_mutex_destroy(&group->lock);
    memset(group, 0, sizeof(*group));
}

int backend_sched_init(struct ftl_backend_sched *sched,
                       const struct ftl_config *cfg)
{
    u32 ch;
    int rc;

    if (!sched || !cfg ||
        cfg->channel_count == 0 ||
        cfg->dies_per_chip == 0 ||
        cfg->planes_per_die == 0) {
        return HFSSS_ERR_INVAL;
    }

    memset(sched, 0, sizeof(*sched));
    rc = pthread_mutex_init(&sched->lock, NULL);
    if (rc != 0) {
        return HFSSS_ERR_NOMEM;
    }

    sched->channel_count = cfg->channel_count;
    sched->channel_thread_count = cfg->channel_count;
    sched->max_backend_ops_inflight =
        cfg->channel_count * cfg->dies_per_chip * cfg->planes_per_die;
    sched->max_gc_ops_inflight =
        backend_sched_max_u32(1, sched->max_backend_ops_inflight / 4);
    sched->max_gc_erase_inflight = cfg->channel_count;
    sched->max_erase_per_channel = 1;
    sched->max_ops_per_die = 1;
    atomic_store(&sched->next_sequence, 1);

    sched->channels = (struct ftl_channel_worker *)calloc(
        sched->channel_count, sizeof(*sched->channels));
    if (!sched->channels) {
        pthread_mutex_destroy(&sched->lock);
        memset(sched, 0, sizeof(*sched));
        return HFSSS_ERR_NOMEM;
    }

    for (ch = 0; ch < sched->channel_count; ch++) {
        struct ftl_channel_worker *worker = &sched->channels[ch];

        worker->channel = ch;
        worker->owner = sched;
        rc = pthread_mutex_init(&worker->lock, NULL);
        if (rc != 0) {
            backend_sched_cleanup(sched);
            return HFSSS_ERR_NOMEM;
        }
        worker->lock_initialized = true;
        rc = pthread_cond_init(&worker->cv, NULL);
        if (rc != 0) {
            backend_sched_cleanup(sched);
            return HFSSS_ERR_NOMEM;
        }
        worker->cv_initialized = true;
        rc = pthread_create(&worker->thread, NULL, backend_worker_loop, worker);
        if (rc != 0) {
            backend_sched_cleanup(sched);
            return HFSSS_ERR_NOMEM;
        }
        worker->thread_started = true;
    }

    sched->initialized = true;
    return HFSSS_OK;
}

void backend_sched_cleanup(struct ftl_backend_sched *sched)
{
    u32 ch;

    if (!sched) {
        return;
    }

    for (ch = 0; ch < sched->channel_count; ch++) {
        struct ftl_channel_worker *worker = &sched->channels[ch];

        if (!worker->lock_initialized || !worker->cv_initialized) {
            continue;
        }
        pthread_mutex_lock(&worker->lock);
        worker->stop = true;
        pthread_cond_broadcast(&worker->cv);
        pthread_mutex_unlock(&worker->lock);
    }

    for (ch = 0; ch < sched->channel_count; ch++) {
        struct ftl_channel_worker *worker = &sched->channels[ch];

        if (worker->thread_started) {
            pthread_join(worker->thread, NULL);
            worker->thread_started = false;
        }
        if (worker->cv_initialized) {
            pthread_cond_destroy(&worker->cv);
            worker->cv_initialized = false;
        }
        if (worker->lock_initialized) {
            pthread_mutex_destroy(&worker->lock);
            worker->lock_initialized = false;
        }
    }

    free(sched->channels);
    if (sched->initialized) {
        pthread_mutex_destroy(&sched->lock);
    } else if (sched->channels || sched->channel_count > 0) {
        pthread_mutex_destroy(&sched->lock);
    }
    memset(sched, 0, sizeof(*sched));
}

int backend_sched_submit(struct ftl_backend_sched *sched,
                         struct ftl_backend_op *op)
{
    struct ftl_channel_worker *worker;

    if (!sched || !sched->initialized || !op ||
        op->ppn.bits.channel >= sched->channel_count ||
        op->priority >= FTL_BACKEND_PRIORITY_COUNT) {
        return HFSSS_ERR_INVAL;
    }

    pthread_mutex_lock(&sched->lock);
    if (sched->backend_ops_inflight >= sched->max_backend_ops_inflight ||
        (backend_sched_is_gc_op(op) &&
         sched->gc_ops_inflight >= sched->max_gc_ops_inflight) ||
        (backend_sched_is_gc_erase(op) &&
         sched->gc_erase_inflight >= sched->max_gc_erase_inflight)) {
        pthread_mutex_unlock(&sched->lock);
        return HFSSS_ERR_BUSY;
    }

    sched->backend_ops_inflight++;
    if (backend_sched_is_gc_op(op)) {
        sched->gc_ops_inflight++;
    }
    if (backend_sched_is_gc_erase(op)) {
        sched->gc_erase_inflight++;
    }
    op->sequence = atomic_fetch_add(&sched->next_sequence, 1);
    pthread_mutex_unlock(&sched->lock);

    backend_group_add(op->group);

    worker = &sched->channels[op->ppn.bits.channel];
    pthread_mutex_lock(&worker->lock);
    if (worker->stop) {
        pthread_mutex_unlock(&worker->lock);
        backend_sched_finish(sched, op, HFSSS_ERR_BUSY);
        return HFSSS_ERR_BUSY;
    }
    backend_queue_push(&worker->queues[op->priority], op);
    pthread_cond_signal(&worker->cv);
    pthread_mutex_unlock(&worker->lock);

    return HFSSS_OK;
}

void backend_sched_wait_group(struct ftl_backend_group *group)
{
    if (!group || !group->initialized) {
        return;
    }

    pthread_mutex_lock(&group->lock);
    while (group->pending > 0) {
        pthread_cond_wait(&group->cv, &group->lock);
    }
    pthread_mutex_unlock(&group->lock);
}
