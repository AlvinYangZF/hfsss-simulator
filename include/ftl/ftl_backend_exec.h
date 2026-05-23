#ifndef __HFSSS_FTL_BACKEND_EXEC_H
#define __HFSSS_FTL_BACKEND_EXEC_H

#include "common/common.h"
#include "ftl/backend_sched.h"

struct ftl_ctx;

int ftl_backend_submit_read(struct ftl_ctx *ctx, union ppn ppn,
                            void *data, void *spare,
                            enum ftl_backend_priority prio);
int ftl_backend_submit_program(struct ftl_ctx *ctx, union ppn ppn,
                               const void *data, void *spare,
                               enum ftl_backend_priority prio);
int ftl_backend_submit_erase(struct ftl_ctx *ctx, union ppn ppn,
                             enum ftl_backend_priority prio);

#endif /* __HFSSS_FTL_BACKEND_EXEC_H */
