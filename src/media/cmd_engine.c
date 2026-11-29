#include "media/cmd_engine.h"

#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "common/mutex.h"
#include "media/cmd_legality.h"
#include "media/cmd_state.h"
#include "media/eat.h"
#include "media/nand.h"
#include "media/nand_profile.h"
#include "media/timing.h"

/*
 * HFSSS_FAST_TIMING — skip wall-clock busy-yield waits in the NAND cmd
 * engine while still advancing EAT timestamps.
 *
 * When set to a truthy value (anything other than empty / "0" / "false" /
 * "off"), engine_wait_until_available_mask and engine_run_array_busy do
 * not spin on sched_yield() until real NAND program/erase budgets elapse.
 * Array-busy completes immediately (remaining_ns cleared); EAT stage
 * updates still run so relative resource ordering is preserved.
 *
 * Intended for unit/systest and local GC integrity runs. Leave unset for
 * QEMU blackbox / perf KPI measurement so wall latency stays honest.
 *
 * Cache is process-lifetime; tests that flip the env mid-process must call
 * nand_cmd_engine_reset_fast_timing_cache_for_testing().
 */
static atomic_int g_fast_timing = -1; /* -1 unset, 0 off, 1 on */

static int engine_fast_timing_enabled(void)
{
    int v = atomic_load_explicit(&g_fast_timing, memory_order_acquire);
    if (v == -1) {
        const char *e = getenv("HFSSS_FAST_TIMING");
        if (!e || !*e) {
            v = 0;
        } else if (strcmp(e, "0") == 0 || strcmp(e, "false") == 0 ||
                   strcmp(e, "FALSE") == 0 || strcmp(e, "off") == 0 ||
                   strcmp(e, "OFF") == 0) {
            v = 0;
        } else {
            v = 1;
        }
        atomic_store_explicit(&g_fast_timing, v, memory_order_release);
    }
    return v;
}

void nand_cmd_engine_reset_fast_timing_cache_for_testing(void)
{
    atomic_store_explicit(&g_fast_timing, -1, memory_order_release);
}

/* Wall-clock spin used for timed deadlines (EAT ready, suspend overhead).
 * Event waits (resume/abort acknowledgment) keep yielding regardless. */
static void engine_wall_spin_until(u64 deadline_ns)
{
    if (engine_fast_timing_enabled()) {
        return;
    }
    while (get_time_ns() < deadline_ns) {
        sched_yield();
    }
}

static struct nand_die *engine_get_die(struct nand_device *dev, u32 ch, u32 chip, u32 die)
{
    if (!dev) {
        return NULL;
    }
    if (ch >= dev->channel_count) {
        return NULL;
    }
    struct nand_channel *channel = &dev->channels[ch];
    if (chip >= channel->chip_count) {
        return NULL;
    }
    struct nand_chip *nand_chip = &channel->chips[chip];
    if (die >= nand_chip->die_count) {
        return NULL;
    }
    return &nand_chip->dies[die];
}

static struct nand_channel *engine_get_channel(struct nand_device *dev, u32 ch)
{
    if (!dev || ch >= dev->channel_count) {
        return NULL;
    }
    return &dev->channels[ch];
}

/*
 * Validate that every set bit in plane_mask refers to a plane that
 * exists in the die geometry. Returns HFSSS_OK and writes the popcount
 * to *out_count. For single-bit masks the first (and only) plane index
 * is written to *out_first for backward compat; for multi-bit masks
 * *out_first receives the lowest set bit.
 */
/*
 * Validate the submission-time plane mask against die geometry and
 * profile policy. Geometry rule: every bit in the mask must address a
 * real plane (index < die->plane_count). Profile rule (when a profile
 * is attached): the number of set bits must not exceed
 * profile->mp_rules.max_planes_per_cmd — this captures the spec-level
 * cap the host presents to firmware (ONFI 3.5 and JEDEC Toggle both
 * express a per-command plane cap; different vendors and generations
 * publish different values).
 */
static int engine_validate_planes(const struct nand_profile *profile, u32 plane_mask, u32 plane_count,
                                  u32 *out_count, u32 *out_first)
{
    if (plane_mask == 0) {
        return HFSSS_ERR_INVAL;
    }
    u32 remaining = plane_mask;
    u32 count = 0;
    u32 first = (u32)__builtin_ctz(remaining);
    while (remaining) {
        u32 idx = (u32)__builtin_ctz(remaining);
        if (idx >= plane_count) {
            return HFSSS_ERR_INVAL;
        }
        count++;
        remaining &= remaining - 1;
    }
    if (profile && profile->mp_rules.max_planes_per_cmd > 0 && count > profile->mp_rules.max_planes_per_cmd) {
        return HFSSS_ERR_INVAL;
    }
    if (out_count) {
        *out_count = count;
    }
    if (out_first) {
        *out_first = first;
    }
    return HFSSS_OK;
}

/*
 * Helper to iterate set bits in a plane mask. Usage:
 *   u32 mask = target->plane_mask;
 *   u32 p;
 *   FOR_EACH_PLANE(p, mask) { ... use p ... }
 */
#define FOR_EACH_PLANE(var, mask_copy)                                                                                 \
    for (u32 _m = (mask_copy); _m && ((var) = (u32)__builtin_ctz(_m), 1); _m &= _m - 1)

static enum op_type op_to_eat_op(enum nand_cmd_opcode op)
{
    switch (op) {
    case NAND_OP_READ:
    case NAND_OP_CACHE_READ:
    case NAND_OP_CACHE_READ_END:
        return OP_READ;
    case NAND_OP_PROG:
    case NAND_OP_CACHE_PROG:
        return OP_PROGRAM;
    case NAND_OP_ERASE:
        return OP_ERASE;
    default:
        return OP_READ;
    }
}

static u64 engine_total_budget(struct timing_model *timing, enum nand_cmd_opcode op, u32 page)
{
    switch (op) {
    case NAND_OP_READ:
    case NAND_OP_CACHE_READ:
    case NAND_OP_CACHE_READ_END:
        return timing_get_read_latency(timing, page);
    case NAND_OP_PROG:
    case NAND_OP_CACHE_PROG:
        return timing_get_prog_latency(timing, page);
    case NAND_OP_ERASE:
        return timing_get_erase_latency(timing);
    case NAND_OP_RESET:
    default:
        return 0;
    }
}

static void engine_wait_until_available_mask(struct eat_ctx *eat, enum op_type op, u32 ch, u32 chip, u32 die,
                                             u32 plane_mask)
{
    u64 deadline = 0;
    u32 p;
    FOR_EACH_PLANE(p, plane_mask)
    {
        u64 d = eat_get_max(eat, op, ch, chip, die, p);
        if (d > deadline) {
            deadline = d;
        }
    }
    engine_wall_spin_until(deadline);
}

static void eat_update_stage_mask(struct eat_ctx *eat, enum op_type op, u32 ch, u32 chip, u32 die, u32 plane_mask,
                                  u64 stage_ns)
{
    if (!eat || ch >= MAX_CHANNELS || chip >= MAX_CHIPS_PER_CHANNEL || die >= MAX_DIES_PER_CHIP) {
        return;
    }

    u64 new_eat = get_time_ns() + stage_ns;

    mutex_lock(&eat->lock, 0);
    switch (op) {
    case OP_READ:
    case OP_PROGRAM:
    case OP_ERASE:
        break;
    default:
        if (new_eat > eat->channel_eat[ch]) {
            eat->channel_eat[ch] = new_eat;
        }
        break;
    }

    if (new_eat > eat->chip_eat[ch][chip]) {
        eat->chip_eat[ch][chip] = new_eat;
    }

    if (new_eat > eat->die_eat[ch][chip][die]) {
        eat->die_eat[ch][chip][die] = new_eat;
    }

    u32 p;
    FOR_EACH_PLANE(p, plane_mask)
    {
        if (p < MAX_PLANES_PER_DIE && new_eat > eat->plane_eat[ch][chip][die][p]) {
            eat->plane_eat[ch][chip][die][p] = new_eat;
        }
    }
    mutex_unlock(&eat->lock);
}

/*
 * Phase 3 array-busy wait. Returns a completion code describing why the wait
 * ended:
 *   ENGINE_WAIT_DONE     — remaining_ns drained normally, commit can run
 *   ENGINE_WAIT_SUSPEND  — suspend_request observed; remaining_ns has been
 *                          updated to reflect the unconsumed portion, the die
 *                          state has been flipped to DIE_SUSPENDED_*, and the
 *                          loop has already drained the subsequent suspended
 *                          window by waiting for resume (or abort). On return
 *                          the die is back to *_ARRAY_BUSY with a refreshed
 *                          array_started_ns. Caller resumes counting down.
 *   ENGINE_WAIT_ABORT    — abort_epoch changed (reset-during-suspend, or
 *                          reset-while-spinning). Caller MUST skip the
 *                          commit hook and drive the die to IDLE. remaining_ns
 *                          is zeroed.
 *
 * The loop runs with no locks held except for the brief die_lock windows it
 * opens to inspect/mutate cmd_state. That matches the Phase 2 lock discipline.
 */
enum engine_wait_result {
    ENGINE_WAIT_DONE = 0,
    ENGINE_WAIT_SUSPEND,
    ENGINE_WAIT_ABORT,
};

static enum engine_wait_result engine_run_array_busy(struct nand_device *dev, struct nand_die *die,
                                                     enum nand_cmd_opcode op, const struct nand_cmd_target *target,
                                                     u32 epoch_at_submit)
{
    for (;;) {
        if (atomic_load(&die->cmd_state.abort_epoch) != epoch_at_submit) {
            /* Reset already forced state to DIE_IDLE + in_flight=false
             * under die_lock. We return immediately without touching
             * cmd_state — any mutation here would race with whatever op
             * (if any) the die owner starts next. The caller skips its
             * final cleanup block entirely. */
            return ENGINE_WAIT_ABORT;
        }

        if (atomic_load(&die->cmd_state.suspend_request)) {
            /* Account the drained portion of this array-busy segment and
             * flip to the suspended state under die_lock. Recheck abort
             * inside the lock window to avoid overwriting a concurrent
             * reset's clean state with DIE_SUSPENDED_*. */
            ticket_lock_lock(&die->die_lock);
            if (atomic_load(&die->cmd_state.abort_epoch) != epoch_at_submit) {
                ticket_lock_unlock(&die->die_lock);
                return ENGINE_WAIT_ABORT;
            }
            u64 now = get_time_ns();
            u64 elapsed = now - die->cmd_state.array_started_ns;
            if (elapsed > die->cmd_state.remaining_ns) {
                elapsed = die->cmd_state.remaining_ns;
            }
            die->cmd_state.remaining_ns -= elapsed;
            if (op == NAND_OP_PROG) {
                die->cmd_state.state = DIE_SUSPENDED_PROG;
            } else {
                die->cmd_state.state = DIE_SUSPENDED_ERASE;
            }
            die->cmd_state.last_suspend_ts_ns = now;
            die->cmd_state.suspend_count++;
            atomic_store(&die->cmd_state.suspend_request, 0);
            ticket_lock_unlock(&die->die_lock);

            /* Charge tSSBSY to EAT and drain the matching wall-clock so
             * the overhead is reflected in both statistics and observable
             * latency. */
            u64 sus_ov = timing_get_suspend_overhead_ns(dev->timing);
            enum op_type sus_eat_op = (op == NAND_OP_PROG) ? OP_PROGRAM : OP_ERASE;
            if (sus_ov > 0) {
                eat_update_stage_mask(dev->eat, sus_eat_op, target->ch, target->chip, target->die, target->plane_mask,
                                      sus_ov);
            }
            u64 sus_deadline = get_time_ns() + sus_ov;
            engine_wall_spin_until(sus_deadline);

            /* Wait for resume or abort. While suspended the die state is
             * DIE_SUSPENDED_*; resume flips it back to *_ARRAY_BUSY. The
             * spin-and-yield pattern bounds CPU cost during test-driven
             * suspend windows. This is an event wait, not a timed budget,
             * so FAST_TIMING does not short-circuit it. */
            for (;;) {
                if (atomic_load(&die->cmd_state.abort_epoch) != epoch_at_submit) {
                    return ENGINE_WAIT_ABORT;
                }
                enum nand_die_state s;
                ticket_lock_lock(&die->die_lock);
                s = die->cmd_state.state;
                ticket_lock_unlock(&die->die_lock);
                if (s == DIE_PROG_ARRAY_BUSY || s == DIE_ERASE_ARRAY_BUSY) {
                    break;
                }
                sched_yield();
            }

            /* Resumed: reset the segment anchor so the next iteration
             * measures elapsed time from the resume point, not the original
             * submit. Resume overhead was already accounted for by the
             * resume submit path. */
            ticket_lock_lock(&die->die_lock);
            die->cmd_state.array_started_ns = get_time_ns();
            ticket_lock_unlock(&die->die_lock);
            continue;
        }

        /* Fast timing: complete array-busy without waiting out the wall
         * NAND budget. EAT was already charged on the submit/setup path. */
        if (engine_fast_timing_enabled()) {
            ticket_lock_lock(&die->die_lock);
            die->cmd_state.remaining_ns = 0;
            ticket_lock_unlock(&die->die_lock);
            return ENGINE_WAIT_DONE;
        }

        u64 now = get_time_ns();
        u64 elapsed = now - die->cmd_state.array_started_ns;
        if (elapsed >= die->cmd_state.remaining_ns) {
            ticket_lock_lock(&die->die_lock);
            die->cmd_state.remaining_ns = 0;
            ticket_lock_unlock(&die->die_lock);
            return ENGINE_WAIT_DONE;
        }
        sched_yield();
    }
}

static int engine_submit(struct nand_device *dev, enum nand_cmd_opcode op, const struct nand_cmd_target *target,
                         const struct nand_cmd_ops *ops, void *cb_ctx)
{
    if (!dev || !dev->eat || !dev->timing || !target) {
        return HFSSS_ERR_INVAL;
    }

    u32 plane_count = 0;
    u32 plane_first = 0;
    struct nand_die *die = engine_get_die(dev, target->ch, target->chip, target->die);
    if (!die) {
        return HFSSS_ERR_INVAL;
    }
    int rc = engine_validate_planes(dev->profile, target->plane_mask, die->plane_count, &plane_count, &plane_first);
    if (rc != HFSSS_OK) {
        return rc;
    }

    struct nand_channel *channel = engine_get_channel(dev, target->ch);
    if (!channel) {
        return HFSSS_ERR_INVAL;
    }

    /*
     * Channel-level serialization is the first-order command submission
     * boundary in early phases; per-die work is gated underneath it. The
     * die_lock is held only across the short cmd_state transactional
     * updates (begin, each advance_phase, completion) so a concurrent
     * status reader can take a coherent snapshot while the command is
     * busy-waiting or running its commit hook — satisfying the
     * "status observable concurrently with in-flight command" contract
     * in the design spec concurrency section.
     *
     * Phase 3: for PROG/ERASE submissions the channel lock is released
     * across the array-busy wait so a suspend submitted by another thread
     * can acquire it and set the interrupt flag. The die state machine
     * still prevents a second PROG/ERASE from sneaking in because the
     * legality matrix rejects non-suspend ops in DIE_*_ARRAY_BUSY.
     */
    ticket_lock_lock(&channel->lock);
    ticket_lock_lock(&die->die_lock);

    /* Implicit cache sequence termination: if a non-cache command is
     * submitted while a cache sequence is active, force the die back
     * to IDLE so the legality check accepts the new command. */
    if (die->cmd_state.cache_active && op != NAND_OP_CACHE_READ && op != NAND_OP_CACHE_READ_END &&
        op != NAND_OP_CACHE_PROG) {
        die->cmd_state.cache_active = false;
        die->cmd_state.cache_seq_count = 0;
        die->cmd_state.state = DIE_IDLE;
        die->cmd_state.phase = CMD_PHASE_COMPLETE;
        die->cmd_state.in_flight = false;
    }

    if (!nand_cmd_is_legal_for_profile_state(dev->profile, die->cmd_state.state, op)) {
        ticket_lock_unlock(&die->die_lock);
        ticket_lock_unlock(&channel->lock);
        return HFSSS_ERR_BUSY;
    }

    /*
     * Read-during-suspend conflict gate. A read against the same physical
     * page as the suspended program (or the same block as the suspended
     * erase) returns BUSY without touching cmd_state. Non-conflicting reads
     * fall through to the normal begin() path below and preserve the
     * suspension context because non-conflict read state transitions are
     * engine-managed around the existing fields — see the DIE_SUSPENDED_*
     * arm in nand_cmd_next_state_on_accept.
     */
    if (op == NAND_OP_READ &&
        (die->cmd_state.state == DIE_SUSPENDED_PROG || die->cmd_state.state == DIE_SUSPENDED_ERASE)) {
        const struct nand_cmd_target *s = &die->cmd_state.suspended_target;
        bool planes_overlap = (target->plane_mask & s->plane_mask) != 0;
        bool conflict = false;
        if (planes_overlap) {
            if (die->cmd_state.state == DIE_SUSPENDED_PROG) {
                conflict = (target->block == s->block && target->page == s->page);
            } else {
                conflict = (target->block == s->block);
            }
        }
        if (conflict) {
            ticket_lock_unlock(&die->die_lock);
            ticket_lock_unlock(&channel->lock);
            return HFSSS_ERR_BUSY;
        }
    }

    /*
     * Non-conflicting read during a suspended PROG/ERASE takes a fast path
     * that runs the read entirely on the caller's stack: the suspension
     * context (state/phase/opcode/target/remaining_ns/suspend_count/
     * in_flight) must not be disturbed, and the lightweight path matches
     * the Phase 2 identity/status discipline for mid-flight observability.
     */
    const bool is_read_during_suspend = (op == NAND_OP_READ) && (die->cmd_state.state == DIE_SUSPENDED_PROG ||
                                                                 die->cmd_state.state == DIE_SUSPENDED_ERASE);

    u64 total_ns = engine_total_budget(dev->timing, op, target->page);
    enum op_type eat_op = op_to_eat_op(op);
    u64 cache_overlap_ns = 0;
    if (op == NAND_OP_CACHE_READ) {
        cache_overlap_ns = timing_get_data_cache_busy_read_ns(dev->timing, target->page);
    } else if (op == NAND_OP_CACHE_PROG) {
        cache_overlap_ns = timing_get_cache_busy_ns(dev->timing, target->page);
    }
    u64 setup_ns = 0;
    u64 array_ns = 0;
    u64 xfer_ns = 0;
    nand_cmd_stage_budget(op, total_ns, cache_overlap_ns, &setup_ns, &array_ns, &xfer_ns);
    int stage_rc = HFSSS_OK;

    if (is_read_during_suspend) {
        ticket_lock_unlock(&die->die_lock);

        /* Skip the EAT wait: the suspended PROG/ERASE already booked its
         * full array_ns into EAT, so eat_get_max would return a deadline
         * in the future that blocks until the PROG/ERASE would have
         * completed. The ONFI contract says a legal read during suspend
         * runs in the suspended window, not after the suspended op. The
         * read's own EAT stages are still committed below so subsequent
         * operations see the correct timeline. */

        if (ops && ops->on_setup_commit) {
            stage_rc = ops->on_setup_commit(cb_ctx);
        }
        if (stage_rc == HFSSS_OK) {
            eat_update_stage_mask(dev->eat, eat_op, target->ch, target->chip, target->die, target->plane_mask,
                                  setup_ns);
            eat_update_stage_mask(dev->eat, eat_op, target->ch, target->chip, target->die, target->plane_mask,
                                  array_ns);
            if (ops && ops->on_array_commit) {
                stage_rc = ops->on_array_commit(cb_ctx);
            }
        }
        if (stage_rc == HFSSS_OK) {
            eat_update_stage_mask(dev->eat, eat_op, target->ch, target->chip, target->die, target->plane_mask, xfer_ns);
            if (ops && ops->on_data_xfer_commit) {
                stage_rc = ops->on_data_xfer_commit(cb_ctx);
            }
        }

        ticket_lock_unlock(&channel->lock);
        return stage_rc;
    }

    bool is_cache_continuation = die->cmd_state.cache_active &&
                                 (op == NAND_OP_CACHE_READ || op == NAND_OP_CACHE_PROG || op == NAND_OP_CACHE_READ_END);
    nand_cmd_state_begin(&die->cmd_state, op, target, total_ns);
    u32 epoch_at_submit = atomic_load(&die->cmd_state.abort_epoch);
    ticket_lock_unlock(&die->die_lock);

    /* Cache continuations skip the EAT wait — the overlap means the new
     * page's stages run in parallel with the previous page's trailing
     * stage. The EAT charges below reflect the overlapped budget. */
    if (!is_cache_continuation) {
        engine_wait_until_available_mask(dev->eat, eat_op, target->ch, target->chip, target->die, target->plane_mask);
    }

    enum engine_wait_result wait_rc = ENGINE_WAIT_DONE;

    /* Check for abort before each stage. The epoch comparison detects
     * resets even if a new command was submitted after the reset (which
     * would have left abort_epoch at the incremented value). */
    if (atomic_load(&die->cmd_state.abort_epoch) != epoch_at_submit) {
        wait_rc = ENGINE_WAIT_ABORT;
    }

    /* Setup stage runs the setup hook first so address/target validation can
     * reject the command without burning any array/xfer time, matching the
     * legacy short-circuit where a failed read of an unwritten page consumed
     * no EAT. */
    if (wait_rc != ENGINE_WAIT_ABORT && ops && ops->on_setup_commit) {
        stage_rc = ops->on_setup_commit(cb_ctx);
    }
    if (wait_rc != ENGINE_WAIT_ABORT && stage_rc == HFSSS_OK) {
        eat_update_stage_mask(dev->eat, eat_op, target->ch, target->chip, target->die, target->plane_mask, setup_ns);
    }

    /* Array-busy stage: EAT is committed before the commit hook so the
     * caller-visible completion boundary is reached at the start of the
     * array mutation, matching the legacy eat-before-memcpy ordering. */
    if (wait_rc != ENGINE_WAIT_ABORT && stage_rc == HFSSS_OK) {
        ticket_lock_lock(&die->die_lock);
        enum nand_die_state next_array_state = nand_cmd_next_state_on_complete(die->cmd_state.state, op);
        nand_cmd_state_advance_phase(&die->cmd_state, CMD_PHASE_ARRAY_BUSY, next_array_state);
        die->cmd_state.array_budget_ns = array_ns;
        die->cmd_state.remaining_ns = array_ns;
        die->cmd_state.array_started_ns = get_time_ns();
        ticket_lock_unlock(&die->die_lock);

        eat_update_stage_mask(dev->eat, eat_op, target->ch, target->chip, target->die, target->plane_mask, array_ns);

        if (op == NAND_OP_PROG || op == NAND_OP_ERASE) {
            /* Drop the channel lock so a concurrent suspend/reset submit
             * can reach the die. The die state machine guards against any
             * other submit type sneaking in during the window. */
            ticket_lock_unlock(&channel->lock);
            wait_rc = engine_run_array_busy(dev, die, op, target, epoch_at_submit);
            ticket_lock_lock(&channel->lock);
        }

        /*
         * Recheck abort and run the commit callback under die_lock so
         * reset cannot interleave between the check and the commit.
         * Reset takes die_lock across its entire critical section
         * (stamp + state reset + epoch store); serializing here makes
         * the ordering deterministic:
         *   - worker wins: lock -> old epoch observed -> commit runs
         *     under lock -> unlock. Reset then acquires the lock and
         *     stamps the now-committed page, which is the correct
         *     abort-evidence outcome.
         *   - reset wins: reset's lock ordering puts the epoch store
         *     and page stamp ahead of the worker's recheck. Worker
         *     then acquires the lock, sees the new epoch, and skips
         *     the commit entirely so caller data cannot overwrite the
         *     DEAD stamp.
         * Without this serialization there is a window between the
         * pre-fix recheck and the commit call in which reset could
         * stamp DEAD and increment the epoch, only to have the commit
         * overwrite it — the race the reviewer flagged.
         */
        ticket_lock_lock(&die->die_lock);
        if (wait_rc == ENGINE_WAIT_DONE && atomic_load(&die->cmd_state.abort_epoch) != epoch_at_submit) {
            wait_rc = ENGINE_WAIT_ABORT;
        }
        if (wait_rc == ENGINE_WAIT_ABORT) {
            stage_rc = HFSSS_ERR_BUSY;
        } else if (ops && ops->on_array_commit) {
            stage_rc = ops->on_array_commit(cb_ctx);
        }
        ticket_lock_unlock(&die->die_lock);
    }

    /* Data transfer stage is only exercised by the read path today, but the
     * transition is wired so future opcodes can plug in without engine
     * changes. */
    if (stage_rc == HFSSS_OK && (op == NAND_OP_READ || op == NAND_OP_CACHE_READ || op == NAND_OP_CACHE_READ_END)) {
        ticket_lock_lock(&die->die_lock);
        enum nand_die_state next_xfer_state = nand_cmd_next_state_on_complete(die->cmd_state.state, op);
        nand_cmd_state_advance_phase(&die->cmd_state, CMD_PHASE_DATA_XFER, next_xfer_state);
        ticket_lock_unlock(&die->die_lock);
        eat_update_stage_mask(dev->eat, eat_op, target->ch, target->chip, target->die, target->plane_mask, xfer_ns);
        if (ops && ops->on_data_xfer_commit) {
            stage_rc = ops->on_data_xfer_commit(cb_ctx);
        }
    }

    /* On abort the reset path already force-cleaned cmd_state. Touching
     * it again would race with any new op the die owner starts after the
     * reset. Skip the final cleanup entirely — just release the channel
     * lock (re-acquired above) and return the abort error code. */
    if (wait_rc == ENGINE_WAIT_ABORT) {
        ticket_lock_unlock(&channel->lock);
        return HFSSS_ERR_BUSY;
    }

    /* Cache sequence continuation: leave the die in the appropriate
     * mid-pipeline state so the next cache command can be accepted
     * by the legality matrix. The die goes to IDLE only when the
     * sequence terminates (CACHE_READ_END, or a non-cache op). */
    bool die_went_idle = false;

    ticket_lock_lock(&die->die_lock);
    die->cmd_state.result_status = stage_rc;

    bool keep_active = (stage_rc == HFSSS_OK) && die->cmd_state.cache_active;
    if (keep_active && op == NAND_OP_CACHE_READ) {
        /* Leave in DATA_XFER so next CACHE_READ / CACHE_READ_END is legal.
         * The overlap window is time-bounded by tDCBSYR1 so status
         * snapshots report a finite remaining-time instead of an
         * indefinite latch. */
        u64 dcbsy = timing_get_data_cache_busy_read_ns(dev->timing, target->page);
        die->cmd_state.phase = CMD_PHASE_DATA_XFER;
        die->cmd_state.state = DIE_READ_DATA_XFER;
        die->cmd_state.in_flight = true;
        die->cmd_state.remaining_ns = dcbsy;
        die->cmd_state.array_budget_ns = dcbsy;
        die->cmd_state.array_started_ns = get_time_ns();
    } else if (keep_active && op == NAND_OP_CACHE_PROG) {
        /* Leave in ARRAY_BUSY so next CACHE_PROG is legal.
         * The overlap window is time-bounded by tCBSY. */
        u64 cbsy = timing_get_cache_busy_ns(dev->timing, target->page);
        die->cmd_state.phase = CMD_PHASE_ARRAY_BUSY;
        die->cmd_state.state = DIE_PROG_ARRAY_BUSY;
        die->cmd_state.in_flight = true;
        die->cmd_state.remaining_ns = cbsy;
        die->cmd_state.array_budget_ns = cbsy;
        die->cmd_state.array_started_ns = get_time_ns();
    } else {
        /* Normal completion or cache-end: drive to IDLE. */
        die->cmd_state.in_flight = false;
        die->cmd_state.phase = CMD_PHASE_COMPLETE;
        die->cmd_state.state = DIE_IDLE;
        die->cmd_state.remaining_ns = 0;
        die->cmd_state.array_budget_ns = 0;
        die->cmd_state.array_started_ns = 0;
        die->cmd_state.cache_active = false;
        die->cmd_state.cache_seq_count = 0;
        atomic_store(&die->cmd_state.suspend_request, 0);
        if (op == NAND_OP_PROG || op == NAND_OP_ERASE || op == NAND_OP_CACHE_PROG) {
            die->cmd_state.latched_fail = (stage_rc != HFSSS_OK);
        }
        die_went_idle = true;
    }
    ticket_lock_unlock(&die->die_lock);
    ticket_lock_unlock(&channel->lock);

    /* Anchor A: optional die-ready notifier. Fires after both locks
     * are released so that ticket-lock waiters do not spin through
     * the notifier body. The IDLE-state cleanup is complete at this
     * point; re-submitters that race in before the notifier fires
     * will observe the die IDLE and proceed without queueing — safe
     * because the notifier only dequeues waiters that were already
     * queued. NULL hook is the default — zero overhead for callers
     * that do not install a dispatcher. */
    if (die_went_idle && dev->die_ready_notifier) {
        dev->die_ready_notifier(dev, target->ch, target->chip, target->die);
    }
    return stage_rc;
}

int nand_cmd_engine_init(struct nand_device *dev, struct eat_ctx *eat, struct timing_model *timing,
                         const struct nand_profile *profile)
{
    if (!dev) {
        return HFSSS_ERR_INVAL;
    }
    if (eat) {
        dev->eat = eat;
    }
    if (timing) {
        dev->timing = timing;
    }
    if (profile) {
        dev->profile = profile;
    }
    return HFSSS_OK;
}

void nand_cmd_engine_cleanup(struct nand_device *dev)
{
    (void)dev;
}

int nand_cmd_engine_submit_read(struct nand_device *dev, const struct nand_cmd_target *target,
                                const struct nand_cmd_ops *ops, void *cb_ctx)
{
    return engine_submit(dev, NAND_OP_READ, target, ops, cb_ctx);
}

int nand_cmd_engine_submit_program(struct nand_device *dev, const struct nand_cmd_target *target,
                                   const struct nand_cmd_ops *ops, void *cb_ctx)
{
    return engine_submit(dev, NAND_OP_PROG, target, ops, cb_ctx);
}

int nand_cmd_engine_submit_erase(struct nand_device *dev, const struct nand_cmd_target *target,
                                 const struct nand_cmd_ops *ops, void *cb_ctx)
{
    return engine_submit(dev, NAND_OP_ERASE, target, ops, cb_ctx);
}

int nand_cmd_engine_submit_reset(struct nand_device *dev, const struct nand_cmd_target *target)
{
    if (!dev || !target) {
        return HFSSS_ERR_INVAL;
    }

    struct nand_die *die = engine_get_die(dev, target->ch, target->chip, target->die);
    if (!die) {
        return HFSSS_ERR_INVAL;
    }

    /*
     * Reset takes only the die lock so it can abort an in-flight PROG/ERASE
     * whose worker is spinning in engine_run_array_busy with the channel
     * lock released. The force-reset writes a clean state and sets
     * abort_epoch so the worker — if one exists — will observe the change
     * on its next iteration and return ENGINE_WAIT_ABORT. The worker's
     * engine_submit final block is skipped on abort so it cannot overwrite
     * the clean state written here.
     */
    ticket_lock_lock(&die->die_lock);

    if (!nand_cmd_is_legal_for_profile_state(dev->profile, die->cmd_state.state, NAND_OP_RESET)) {
        ticket_lock_unlock(&die->die_lock);
        return HFSSS_ERR_BUSY;
    }

    /* Profile reset policy: when abort_inflight_on_reset is false the engine
     * refuses to interrupt an in-flight or suspended command — the caller
     * must wait for natural completion (or use a profile that allows abort).
     * Default profiles all set this to true, preserving legacy behavior. */
    if (dev->profile && !dev->profile->reset_policy.abort_inflight_on_reset) {
        if (die->cmd_state.state != DIE_IDLE && die->cmd_state.state != DIE_RESETTING) {
            ticket_lock_unlock(&die->die_lock);
            return HFSSS_ERR_BUSY;
        }
    }

    /*
     * Stamp the abort pattern only onto pages whose PROG / ERASE was
     * actually mid-flight or suspended when this reset arrived. Scope
     * is intentionally narrower than "any non-IDLE state":
     *
     *   - PROG_SETUP / ERASE_SETUP are transient states where the
     *     worker has entered engine_submit but no array mutation has
     *     happened yet; stamping DEAD there manufactures fake abort
     *     evidence against a page that still carries either 0xFF or
     *     whatever the caller last committed. The page content is
     *     not a victim of the aborted op.
     *   - CACHE_PROG commits its payload synchronously inside
     *     engine_submit before the die transitions to the
     *     PROG_ARRAY_BUSY trailing window that indicates "cache
     *     sequence is open for the next page". A reset in that window
     *     lands after the commit, and stamping would overwrite a
     *     valid, already-persisted page.
     *
     * The four states that legitimately indicate an aborted array
     * mutation are PROG_ARRAY_BUSY / ERASE_ARRAY_BUSY (worker still
     * spinning) and SUSPENDED_PROG / SUSPENDED_ERASE (worker parked
     * mid-op). For those, the target page (or every page in the target
     * block for erase) is a victim of the abort and must carry DEAD
     * so downstream tooling can distinguish it from clean data.
     *
     * Snapshot the target before nand_cmd_state_init wipes it. The
     * worker (if any) is still spinning on the array-busy path and has
     * not yet observed the abort; doing the stamp under die_lock before
     * releasing, together with the matching die_lock around the
     * worker's recheck + commit (see the array-busy block at the top
     * of this file), closes the race where commit would overwrite the
     * DEAD stamp.
     */
    {
        enum nand_cmd_opcode aborted_op = die->cmd_state.opcode;
        struct nand_cmd_target aborted_tgt = die->cmd_state.target;
        enum nand_die_state prev_state = die->cmd_state.state;

        bool in_prog_mutation = (prev_state == DIE_PROG_ARRAY_BUSY || prev_state == DIE_SUSPENDED_PROG);
        bool in_erase_mutation = (prev_state == DIE_ERASE_ARRAY_BUSY || prev_state == DIE_SUSPENDED_ERASE);

        /* CACHE_PROG is explicitly excluded: even though it can leave
         * the die in PROG_ARRAY_BUSY for the trailing tCBSY window, at
         * that point its commit already ran synchronously. */
        bool stamp_page = (aborted_op == NAND_OP_PROG) && in_prog_mutation;
        bool stamp_block = (aborted_op == NAND_OP_ERASE) && in_erase_mutation;

        if ((stamp_page || stamp_block) && aborted_tgt.plane_mask != 0) {
            u32 p;
            FOR_EACH_PLANE(p, aborted_tgt.plane_mask)
            {
                struct nand_block *blk =
                    nand_get_block(dev, target->ch, target->chip, target->die, p, aborted_tgt.block);
                if (!blk) {
                    continue;
                }
                if (stamp_block) {
                    for (u32 pg = 0; pg < blk->page_count; pg++) {
                        nand_stamp_abort_pattern(&blk->pages[pg], dev->page_size);
                    }
                } else {
                    if (aborted_tgt.page < blk->page_count) {
                        nand_stamp_abort_pattern(&blk->pages[aborted_tgt.page], dev->page_size);
                    }
                }
                /*
                 * Propagate the dirty bit to the containing block.
                 * media_save_incremental short-circuits on !blk->dirty
                 * and never walks to the page-level dirty flags, so
                 * marking the pages alone would let a reset-aborted
                 * page fall out of the next incremental checkpoint and
                 * come back as stale pre-abort data after reload. The
                 * page-level dirty bit is still set by
                 * nand_stamp_abort_pattern so the page's own metadata
                 * is not skipped once the block reaches the walker.
                 */
                blk->dirty = true;
            }
        }
    }

    /* Increment the abort epoch so any running worker (past or present)
     * detects the reset via its saved epoch snapshot. Save the new epoch
     * before zeroing the rest of cmd_state so the memset in
     * nand_cmd_state_init does not revert it to zero. */
    u32 new_epoch = atomic_load(&die->cmd_state.abort_epoch) + 1;

    /* Full state reset: zero every field to canonical post-reset baseline
     * so enhanced status never leaks stale opcode, target, timestamps,
     * or suspend counters from the prior operation. */
    nand_cmd_state_init(&die->cmd_state);
    die->cmd_state.phase = CMD_PHASE_COMPLETE;
    atomic_store(&die->cmd_state.abort_epoch, new_epoch);

    /* Anchor B: optional die-ready notifier on the reset force-clear path.
     * Fires after die_lock is released so ticket-lock waiters do not
     * spin through the notifier body. The canonical post-reset state is
     * already installed at this point. */
    ticket_lock_unlock(&die->die_lock);

    if (dev->die_ready_notifier) {
        dev->die_ready_notifier(dev, target->ch, target->chip, target->die);
    }

    return HFSSS_OK;
}

/*
 * Suspend/resume submission path. Suspend sets an atomic interrupt flag
 * that the array-busy spin observes; it then waits (briefly) for the spin
 * to acknowledge the transition by flipping state to DIE_SUSPENDED_*, so
 * the caller can immediately issue a conflict-checked read afterward with
 * deterministic ordering. Resume does the opposite: it flips state back to
 * DIE_*_ARRAY_BUSY and charges tRSBSY against EAT so timing stats reflect
 * the overhead.
 */
static int engine_submit_suspend(struct nand_device *dev, enum nand_cmd_opcode op, const struct nand_cmd_target *target)
{
    if (!dev || !target) {
        return HFSSS_ERR_INVAL;
    }
    if (op != NAND_OP_PROG_SUSPEND && op != NAND_OP_ERASE_SUSPEND) {
        return HFSSS_ERR_INVAL;
    }

    struct nand_die *die = engine_get_die(dev, target->ch, target->chip, target->die);
    if (!die) {
        return HFSSS_ERR_INVAL;
    }

    ticket_lock_lock(&die->die_lock);
    if (!nand_cmd_is_legal_for_profile_state(dev->profile, die->cmd_state.state, op)) {
        ticket_lock_unlock(&die->die_lock);
        return HFSSS_ERR_BUSY;
    }
    /* Snapshot the running op's target before the spin can rewrite
     * cmd_state.target. The conflict check in engine_submit reads this
     * field under die_lock. */
    die->cmd_state.suspended_target = die->cmd_state.target;
    atomic_store(&die->cmd_state.suspend_request, 1);
    ticket_lock_unlock(&die->die_lock);

    /* Spin briefly waiting for the running worker to acknowledge the
     * suspend by flipping state. Bounded by the spin interval inside
     * engine_run_array_busy plus tSSBSY. */
    enum nand_die_state want = (op == NAND_OP_PROG_SUSPEND) ? DIE_SUSPENDED_PROG : DIE_SUSPENDED_ERASE;
    for (;;) {
        enum nand_die_state s;
        ticket_lock_lock(&die->die_lock);
        s = die->cmd_state.state;
        ticket_lock_unlock(&die->die_lock);
        if (s == want) {
            return HFSSS_OK;
        }
        if (s == DIE_IDLE) {
            /* The running op raced us to completion. The suspend submit
             * lost the race but the caller-visible contract is
             * unchanged: the die is idle, no op is suspended. Report
             * BUSY so the caller knows the suspend was not honored. */
            return HFSSS_ERR_BUSY;
        }
        sched_yield();
    }
}

static int engine_submit_resume(struct nand_device *dev, enum nand_cmd_opcode op, const struct nand_cmd_target *target)
{
    if (!dev || !target) {
        return HFSSS_ERR_INVAL;
    }
    if (op != NAND_OP_PROG_RESUME && op != NAND_OP_ERASE_RESUME) {
        return HFSSS_ERR_INVAL;
    }

    struct nand_die *die = engine_get_die(dev, target->ch, target->chip, target->die);
    if (!die) {
        return HFSSS_ERR_INVAL;
    }

    ticket_lock_lock(&die->die_lock);
    if (!nand_cmd_is_legal_for_profile_state(dev->profile, die->cmd_state.state, op)) {
        ticket_lock_unlock(&die->die_lock);
        return HFSSS_ERR_BUSY;
    }
    u32 suspended_mask = die->cmd_state.suspended_target.plane_mask;
    die->cmd_state.state = (op == NAND_OP_PROG_RESUME) ? DIE_PROG_ARRAY_BUSY : DIE_ERASE_ARRAY_BUSY;
    ticket_lock_unlock(&die->die_lock);

    enum op_type eat_op = (op == NAND_OP_PROG_RESUME) ? OP_PROGRAM : OP_ERASE;
    u64 resume_ov = timing_get_resume_overhead_ns(dev->timing);
    if (resume_ov > 0) {
        eat_update_stage_mask(dev->eat, eat_op, target->ch, target->chip, target->die, suspended_mask, resume_ov);
        /* Drain wall-clock for tRSBSY, symmetric with the tSSBSY
         * wall-clock spin in the suspend arm of engine_run_array_busy. */
        u64 res_deadline = get_time_ns() + resume_ov;
        while (get_time_ns() < res_deadline) {
            /* busy spin */
        }
    }
    return HFSSS_OK;
}

int nand_cmd_engine_submit_prog_suspend(struct nand_device *dev, const struct nand_cmd_target *target)
{
    return engine_submit_suspend(dev, NAND_OP_PROG_SUSPEND, target);
}

int nand_cmd_engine_submit_prog_resume(struct nand_device *dev, const struct nand_cmd_target *target)
{
    return engine_submit_resume(dev, NAND_OP_PROG_RESUME, target);
}

int nand_cmd_engine_submit_erase_suspend(struct nand_device *dev, const struct nand_cmd_target *target)
{
    return engine_submit_suspend(dev, NAND_OP_ERASE_SUSPEND, target);
}

int nand_cmd_engine_submit_erase_resume(struct nand_device *dev, const struct nand_cmd_target *target)
{
    return engine_submit_resume(dev, NAND_OP_ERASE_RESUME, target);
}

int nand_cmd_engine_submit_cache_read(struct nand_device *dev, const struct nand_cmd_target *target,
                                      const struct nand_cmd_ops *ops, void *cb_ctx)
{
    return engine_submit(dev, NAND_OP_CACHE_READ, target, ops, cb_ctx);
}

int nand_cmd_engine_submit_cache_read_end(struct nand_device *dev, const struct nand_cmd_target *target,
                                          const struct nand_cmd_ops *ops, void *cb_ctx)
{
    return engine_submit(dev, NAND_OP_CACHE_READ_END, target, ops, cb_ctx);
}

int nand_cmd_engine_submit_cache_program(struct nand_device *dev, const struct nand_cmd_target *target,
                                         const struct nand_cmd_ops *ops, void *cb_ctx)
{
    return engine_submit(dev, NAND_OP_CACHE_PROG, target, ops, cb_ctx);
}

int nand_cmd_engine_snapshot(struct nand_device *dev, const struct nand_cmd_target *target,
                             struct nand_die_cmd_state *out)
{
    if (!dev || !target || !out) {
        return HFSSS_ERR_INVAL;
    }

    struct nand_die *die = engine_get_die(dev, target->ch, target->chip, target->die);
    if (!die) {
        return HFSSS_ERR_INVAL;
    }

    ticket_lock_lock(&die->die_lock);
    nand_cmd_state_snapshot(&die->cmd_state, out);
    ticket_lock_unlock(&die->die_lock);
    return HFSSS_OK;
}

/*
 * Lightweight status path. LOCKING: die_lock only — the channel lock is
 * deliberately skipped so a status read never blocks on an in-flight command.
 * A snapshot is taken under the die lock, then decoded on the caller's stack.
 */
static int engine_submit_status_byte(struct nand_device *dev, const struct nand_cmd_target *target, u8 *out_byte)
{
    if (!dev || !target || !out_byte) {
        return HFSSS_ERR_INVAL;
    }
    struct nand_die *die = engine_get_die(dev, target->ch, target->chip, target->die);
    if (!die) {
        return HFSSS_ERR_INVAL;
    }

    struct nand_die_cmd_state snap;
    ticket_lock_lock(&die->die_lock);
    if (!nand_cmd_is_legal_for_profile_state(dev->profile, die->cmd_state.state, NAND_OP_READ_STATUS)) {
        ticket_lock_unlock(&die->die_lock);
        return HFSSS_ERR_BUSY;
    }
    nand_cmd_state_snapshot(&die->cmd_state, &snap);
    ticket_lock_unlock(&die->die_lock);

    nand_status_byte_from_cmd_state(&snap, out_byte);
    return HFSSS_OK;
}

static int engine_submit_status_enhanced(struct nand_device *dev, const struct nand_cmd_target *target,
                                         struct nand_status_enhanced *out)
{
    if (!dev || !target || !out) {
        return HFSSS_ERR_INVAL;
    }
    struct nand_die *die = engine_get_die(dev, target->ch, target->chip, target->die);
    if (!die) {
        return HFSSS_ERR_INVAL;
    }

    struct nand_die_cmd_state snap;
    ticket_lock_lock(&die->die_lock);
    if (!nand_cmd_is_legal_for_profile_state(dev->profile, die->cmd_state.state, NAND_OP_READ_STATUS_ENHANCED)) {
        ticket_lock_unlock(&die->die_lock);
        return HFSSS_ERR_BUSY;
    }
    nand_cmd_state_snapshot(&die->cmd_state, &snap);
    ticket_lock_unlock(&die->die_lock);

    nand_status_enhanced_from_cmd_state(&snap, out);
    return HFSSS_OK;
}

/*
 * Identity path for READ_ID / READ_PARAM_PAGE. Takes the channel→die lock
 * order so the data bus is serialized against concurrent submits. The helper
 * performs a pure payload copy and does NOT disturb the in-flight command
 * bookkeeping: it must not touch cmd_state.opcode/target/state/phase/
 * result_status/in_flight/remaining_ns/latched_fail, because identity reads
 * are legal while a program or erase is suspended (DIE_SUSPENDED_*) and
 * clobbering those fields would destroy the suspension context for the
 * later resume path, and would also clear the ONFI sticky FAIL latch on
 * every identity read. EAT is intentionally not advanced: these are
 * bus-bound ops and the current timing model does not expose
 * tWHR / tRR / tDCBSYR1 fidelity — that is a later-phase refinement.
 */
static int engine_submit_identity(struct nand_device *dev, enum nand_cmd_opcode op,
                                  const struct nand_cmd_target *target, void *out)
{
    if (!dev || !target || !out) {
        return HFSSS_ERR_INVAL;
    }
    if (op != NAND_OP_READ_ID && op != NAND_OP_READ_PARAM_PAGE) {
        return HFSSS_ERR_INVAL;
    }

    struct nand_channel *channel = engine_get_channel(dev, target->ch);
    if (!channel) {
        return HFSSS_ERR_INVAL;
    }
    struct nand_die *die = engine_get_die(dev, target->ch, target->chip, target->die);
    if (!die) {
        return HFSSS_ERR_INVAL;
    }

    ticket_lock_lock(&channel->lock);
    ticket_lock_lock(&die->die_lock);

    if (!nand_cmd_is_legal_for_profile_state(dev->profile, die->cmd_state.state, op)) {
        ticket_lock_unlock(&die->die_lock);
        ticket_lock_unlock(&channel->lock);
        return HFSSS_ERR_BUSY;
    }

    if (op == NAND_OP_READ_ID) {
        struct nand_id *dst = (struct nand_id *)out;
        *dst = dev->nand_id;
    } else {
        struct nand_parameter_page *dst = (struct nand_parameter_page *)out;
        *dst = dev->param_page;
    }

    ticket_lock_unlock(&die->die_lock);
    ticket_lock_unlock(&channel->lock);
    return HFSSS_OK;
}

int nand_cmd_engine_submit_read_status(struct nand_device *dev, const struct nand_cmd_target *target,
                                       u8 *out_status_byte)
{
    return engine_submit_status_byte(dev, target, out_status_byte);
}

int nand_cmd_engine_submit_read_status_enhanced(struct nand_device *dev, const struct nand_cmd_target *target,
                                                struct nand_status_enhanced *out)
{
    return engine_submit_status_enhanced(dev, target, out);
}

int nand_cmd_engine_submit_read_id(struct nand_device *dev, const struct nand_cmd_target *target, struct nand_id *out)
{
    return engine_submit_identity(dev, NAND_OP_READ_ID, target, out);
}

int nand_cmd_engine_submit_read_param_page(struct nand_device *dev, const struct nand_cmd_target *target,
                                           struct nand_parameter_page *out)
{
    return engine_submit_identity(dev, NAND_OP_READ_PARAM_PAGE, target, out);
}
