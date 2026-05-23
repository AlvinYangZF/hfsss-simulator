#include "ftl/ftl_backend_exec.h"

#include <string.h>

#include "ftl/ftl.h"
#include "hal/hal.h"

struct ftl_backend_exec_ctx {
    struct ftl_ctx *ftl;
    int status;
};

static void ftl_backend_exec_complete(struct ftl_backend_op *op, int status)
{
    struct ftl_backend_exec_ctx *exec =
        (struct ftl_backend_exec_ctx *)op->opaque;
    struct ftl_ctx *ftl = exec->ftl;
    union ppn ppn = op->ppn;

    if (status != HFSSS_OK) {
        exec->status = status;
        return;
    }

    switch (op->type) {
    case FTL_BACKEND_READ:
        exec->status = hal_nand_read_sync(ftl->hal,
                                          ppn.bits.channel, ppn.bits.chip,
                                          ppn.bits.die, ppn.bits.plane,
                                          ppn.bits.block, ppn.bits.page,
                                          op->data, op->spare);
        break;
    case FTL_BACKEND_PROGRAM:
        exec->status = hal_nand_program_sync(ftl->hal,
                                             ppn.bits.channel, ppn.bits.chip,
                                             ppn.bits.die, ppn.bits.plane,
                                             ppn.bits.block, ppn.bits.page,
                                             op->data, op->spare);
        break;
    case FTL_BACKEND_ERASE:
        exec->status = hal_nand_erase_sync(ftl->hal,
                                           ppn.bits.channel, ppn.bits.chip,
                                           ppn.bits.die, ppn.bits.plane,
                                           ppn.bits.block);
        break;
    default:
        exec->status = HFSSS_ERR_INVAL;
        break;
    }
}

static int ftl_backend_submit_sync(struct ftl_ctx *ctx,
                                   enum ftl_backend_op_type type,
                                   union ppn ppn, void *data, void *spare,
                                   enum ftl_backend_priority prio)
{
    struct ftl_backend_group group;
    struct ftl_backend_op op;
    struct ftl_backend_exec_ctx exec;
    int ret;

    if (!ctx || !ctx->initialized || prio >= FTL_BACKEND_PRIORITY_COUNT) {
        return HFSSS_ERR_INVAL;
    }

    ret = backend_sched_group_init(&group);
    if (ret != HFSSS_OK) {
        return ret;
    }

    memset(&op, 0, sizeof(op));
    exec.ftl = ctx;
    exec.status = HFSSS_OK;
    op.type = type;
    op.priority = prio;
    op.ppn = ppn;
    op.data = data;
    op.spare = spare;
    op.complete = ftl_backend_exec_complete;
    op.opaque = &exec;
    op.group = &group;

    ret = backend_sched_submit(&ctx->backend_sched, &op);
    if (ret == HFSSS_OK) {
        backend_sched_wait_group(&group);
        ret = exec.status;
    }

    backend_sched_group_cleanup(&group);
    return ret;
}

int ftl_backend_submit_read(struct ftl_ctx *ctx, union ppn ppn,
                            void *data, void *spare,
                            enum ftl_backend_priority prio)
{
    if (!data) {
        return HFSSS_ERR_INVAL;
    }
    return ftl_backend_submit_sync(ctx, FTL_BACKEND_READ, ppn, data, spare,
                                   prio);
}

int ftl_backend_submit_program(struct ftl_ctx *ctx, union ppn ppn,
                               const void *data, void *spare,
                               enum ftl_backend_priority prio)
{
    if (!data) {
        return HFSSS_ERR_INVAL;
    }
    return ftl_backend_submit_sync(ctx, FTL_BACKEND_PROGRAM, ppn,
                                   (void *)data, spare, prio);
}

int ftl_backend_submit_erase(struct ftl_ctx *ctx, union ppn ppn,
                             enum ftl_backend_priority prio)
{
    return ftl_backend_submit_sync(ctx, FTL_BACKEND_ERASE, ppn, NULL, NULL,
                                   prio);
}
