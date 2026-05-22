#ifndef __HFSSS_BACKEND_SCHED_H
#define __HFSSS_BACKEND_SCHED_H

#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>

#include "common/common.h"
#include "ftl/mapping.h"

struct ftl_config;

enum ftl_backend_op_type {
    FTL_BACKEND_READ = 0,
    FTL_BACKEND_PROGRAM = 1,
    FTL_BACKEND_ERASE = 2,
};

enum ftl_backend_priority {
    FTL_BACKEND_HOST_READ = 0,
    FTL_BACKEND_HOST_WRITE = 1,
    FTL_BACKEND_GC_RELOCATE_READ = 2,
    FTL_BACKEND_GC_RELOCATE_WRITE = 3,
    FTL_BACKEND_GC_ERASE = 4,
    FTL_BACKEND_BACKGROUND = 5,
    FTL_BACKEND_PRIORITY_COUNT = 6,
};

struct ftl_backend_op;

typedef void (*ftl_backend_complete_fn)(struct ftl_backend_op *op, int status);

struct ftl_backend_group {
    pthread_mutex_t lock;
    pthread_cond_t cv;
    u32 pending;
    int status;
    bool initialized;
};

struct ftl_backend_op {
    enum ftl_backend_op_type type;
    enum ftl_backend_priority priority;
    union ppn ppn;
    void *data;
    void *spare;
    ftl_backend_complete_fn complete;
    void *opaque;
    struct ftl_backend_group *group;

    struct ftl_backend_op *next;
    u64 sequence;
};

struct ftl_backend_queue {
    struct ftl_backend_op *head;
    struct ftl_backend_op *tail;
};

struct ftl_backend_sched;

struct ftl_channel_worker {
    u32 channel;
    pthread_t thread;
    bool thread_started;
    bool lock_initialized;
    bool cv_initialized;
    bool stop;
    pthread_mutex_t lock;
    pthread_cond_t cv;
    struct ftl_backend_queue queues[FTL_BACKEND_PRIORITY_COUNT];
    struct ftl_backend_sched *owner;
};

struct ftl_backend_sched {
    struct ftl_channel_worker *channels;
    u32 channel_count;
    u32 channel_thread_count;
    u32 max_backend_ops_inflight;
    u32 max_gc_ops_inflight;
    u32 max_gc_erase_inflight;
    u32 max_erase_per_channel;
    u32 max_ops_per_die;

    pthread_mutex_t lock;
    _Atomic u64 next_sequence;
    u32 backend_ops_inflight;
    u32 gc_ops_inflight;
    u32 gc_erase_inflight;
    bool initialized;
};

int backend_sched_group_init(struct ftl_backend_group *group);
void backend_sched_group_cleanup(struct ftl_backend_group *group);
int backend_sched_init(struct ftl_backend_sched *sched,
                       const struct ftl_config *cfg);
void backend_sched_cleanup(struct ftl_backend_sched *sched);
int backend_sched_submit(struct ftl_backend_sched *sched,
                         struct ftl_backend_op *op);
void backend_sched_wait_group(struct ftl_backend_group *group);

#endif /* __HFSSS_BACKEND_SCHED_H */
