# Single FTL Read/Write Split + DSB Integration Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Refactor the current multi-worker FTL data path into one authoritative FTL core with separated write/TRIM mutation processing, scalable read workers, DSB-backed multi-stream write placement, and explicit mapping/trim logs.

**Architecture:** Keep a single `struct ftl_ctx` as the owner of mapping, DSB, GC-facing metadata, and backend scheduling. Replace `LBA % FTL_NUM_WORKERS` routing with operation-role routing: write/TRIM/metadata mutations go to one mutation worker, reads go to one or more read workers, and NAND operations are issued through the DSB/backend scheduler. Runtime mapping moves behind a new FTL map layer with lock-light reads and single-writer updates; persistent checkpoint/recovery remains unchanged in this plan.

**Tech Stack:** C11, pthreads, atomics, existing `io_ring`, existing FTL/DSB/backend scheduler modules, existing unit-test harness and Makefile.

**Reference:** `docs/superpowers/specs/2026-05-22-data-superblock-design.md`, PR #127 (`codex/data-superblock-phase1`).

**Prerequisites:** Execute this plan only on top of `codex/data-superblock-phase1` or a later branch that already contains:
- `include/ftl/data_superblock.h` with `struct ftl_dsb_mgr`.
- `include/ftl/backend_sched.h` and `backend_sched_init`.
- `build/bin/test_data_superblock`, `build/bin/test_backend_sched`, and `build/bin/test_mt_ftl` build targets.

Running the command blocks in this plan directly from `master` is expected to fail until those DSB/backend-scheduler prerequisites are present.

**Scope Boundaries:**
- Only FTL-layer files are modified.
- DSB internal policies are not changed: no DSB bad-block replacement design, no DSB member layout rewrite, no DSB retire mechanism changes.
- Power-loss/checkpoint/recovery path is not changed: existing `sb_checkpoint_*`, `sb_recover_*`, and clean power-cycle behavior remain as-is.
- Debug trace/events are added, but visualization, dashboards, and offline analysis tooling are not implemented here.

---

## Implementation Closeout

**Status as of 2026-05-23:** The core refactor landed through PR #129
(`[codex] Refactor FTL worker routing and runtime maps`) and was merged to
`master` as merge commit `f2ee50ce19ed9f16a6292e0dc2170a86d61eff22`.

The unchecked task boxes below are preserved as the original implementation
plan. Treat this closeout section as the authoritative post-merge status.

### Landed In PR #129

- `ftl_mt_submit()` no longer uses `LBA % worker_count` ownership for routing.
- WRITE, TRIM, and FLUSH route to one mutation worker; READ routes round-robin
  across configured read workers.
- Worker idle wait now uses `pthread_cond_wait()` with submit-side wakeup,
  closing the original idle busy-wait issue for FTL workers.
- MT host writes allocate through stream-owned DSB open pointers and use the
  backend scheduler wrapper for NAND program/read operations.
- Runtime `ftl_map` provides L2P lookup/update/trim, P2L reverse lookup, P2L
  collision handling, and `ftl_map_update_if_equal()` for GC remap safety.
- `ftl_map_log` records write, trim, GC remap, and GC skip events in an
  in-memory ring.
- `ftl_trim_log` coalesces adjacent/overlapping ranges, and the worker processes
  large TRIM requests in 4096-page slices with queued-write preemption between
  slices.
- Stream placement supports default, sequential, hot-overwrite, and GC streams,
  with an initial host open-stream cap.
- DSB internals and checkpoint/recovery internals were not intentionally
  changed by this refactor.

### Verification Evidence

The PR #129 final fix commit `540b4f293272a6e11a549fed1eaf4fe8fd81d2fd`
was verified locally before merge with:

```bash
make -j8 build/bin/test_ftl_map build/bin/test_ftl_map_log \
  build/bin/test_ftl_trim_log build/bin/test_ftl_stream \
  build/bin/test_ftl_backend_exec build/bin/test_mt_ftl \
  build/bin/test_gc_mt

build/bin/test_ftl_map
build/bin/test_ftl_map_log
build/bin/test_ftl_trim_log
build/bin/test_ftl_stream
build/bin/test_ftl_backend_exec
build/bin/test_mt_ftl
build/bin/test_gc_mt
git diff --check
```

Observed results:

- `test_ftl_map`: 27/27 passed.
- `test_ftl_map_log`: 17/17 passed.
- `test_ftl_trim_log`: 13/13 passed.
- `test_ftl_stream`: 7/7 passed.
- `test_ftl_backend_exec`: 8/8 passed.
- `test_mt_ftl`: 109/109 passed.
- `test_gc_mt`: 38/38 passed.
- `git diff --check`: no output.

Closeout verification after merge, run on branch
`codex/ftl-refactor-closeout` based on `master`
`f2ee50ce19ed9f16a6292e0dc2170a86d61eff22`:

- `make test`: exited 0.
- `rg -n "lba % FTL_NUM_WORKERS|req->lba %|worker_id = req->lba" include/ftl src/ftl tests -S`:
  no matches.
- `make coverage-clean && make coverage-ut && bash scripts/coverage/ratchet_check.sh`:
  exited 0.
- Coverage summary: lines 84.5% (15956/18893), functions 95.1%
  (1137/1195), branches 67.0% (6929/10345).
- Ratchet result: PASS against `.coverage-baseline.json` floors
  (lines 72.1%, functions 82.3%, branches 52.3%).
- HTML coverage report:
  `build-cov/coverage/ut/index.html`.
- Coverage runner warning: 71 workloads passed and 10 workloads returned
  non-zero under coverage mode while still contributing coverage data:
  `test_perf_validation`, `systest_data_integrity`,
  `systest_error_boundary`, `systest_nvme_compliance`,
  `systest_persistence`, `systest_wear_gc`, `stress_admin_mix`,
  `stress_mixed`, `stress_mixed_trim`, and `stress_rw`.
- GitHub issue #5 was commented and closed after confirming the FTL worker idle
  path now waits on `pthread_cond_wait()` and submit-side wakeups.

### Remaining Follow-Up

- Investigate the coverage-mode warning workloads if the project wants the
  coverage runner itself to report 0 warning/fail workloads; the regular
  `make test` run exited 0.
- Expand `ftl_debug` from the current compact snapshot into the full counter set
  described in this document: routing, map lookup/update, trim coalescing,
  stream selection, DSB reserve pressure, backend submit pressure, and long-tail
  backend waits.
- Replace the remaining fixed-size worker-array compatibility (`FTL_NUM_WORKERS`)
  with explicit configured worker counts if/when the simulator needs to avoid
  starting unused read worker threads.
- Move GC remap through a mutation-worker barrier in a future cleanup if we want
  to remove the long-term dual-write shape between `runtime_map` and TAA.
- Implement the separate FTL dump/rebuild plan in
  `docs/superpowers/plans/2026-05-23-ftl-dump-rebuild.md`.

---

## Current Problems This Plan Fixes

The current async FTL path has a single shared `ftl_ctx`, but it still routes front-end work by `req->lba % FTL_NUM_WORKERS` in `src/ftl/ftl_worker.c`. That creates three issues:

1. Logical-address hash routing is unrelated to backend channel/die capability.
2. Reads, writes, and TRIMs contend in the same worker shape even though they have different consistency needs.
3. Multiple write workers can mutate mapping and DSB open cursors concurrently, forcing locks around structures that should have one mutation owner.

The target design keeps a single FTL and removes LBA-based ownership. Writes and TRIMs are serialized through the mutation worker to make L2P/P2L/DSB/journal updates deterministic. Reads scale through read workers and lock-light mapping lookup. Backend parallelism is provided by channel workers and DSB placement, not by splitting FTL ownership.

---

## Target Architecture

```text
NVMe/NBD/controller submitter
        |
        v
ftl_mt_submit()
        |
        +----------------------+
        | operation-role route |
        +----------+-----------+
                   |
        +----------+------------------------------+
        |                                         |
        v                                         v
write_trim_worker                         read_worker[N]
single metadata mutation owner            lock-light map lookup
        |                                         |
        +-------------------+---------------------+
                            |
                            v
                    ftl_backend_sched
                    per-channel workers
                            |
                            v
                    HAL / NAND simulator
```

### FTL Core Ownership

`struct ftl_ctx` remains the only FTL instance. It owns:

- Runtime L2P/P2L map.
- DSB manager and open DSB pointers.
- Stream manager and per-stream open DSB state.
- Mutation log and TRIM range log.
- Existing GC, WL, ECC, error, stats, and backend scheduler references.

### Front-End Workers

Replace fixed `FTL_NUM_WORKERS` semantics with roles:

```c
enum ftl_worker_role {
    FTL_WORKER_WRITE_TRIM = 0,
    FTL_WORKER_READ = 1,
};

struct ftl_frontend_worker {
    u32 worker_id;
    enum ftl_worker_role role;
    pthread_t thread;
    struct io_ring request_ring;
    struct io_ring completion_ring;
    pthread_mutex_t request_lock;
    pthread_cond_t request_cond;
    bool request_sync_initialized;
    struct ftl_ctx *ftl;
    atomic_bool running;
    u64 ops_completed;
    u64 ops_failed;
};
```

Default worker shape:

```text
write_trim_workers = 1
read_workers       = min(4, max(1, channel_count / 4)) initially
```

The read-worker count must be configurable through `struct ftl_mt_config`, with defaults derived from geometry.

### Routing Rules

```text
READ       -> read worker round-robin or queue-depth-aware least-loaded
WRITE      -> write/TRIM worker
TRIM       -> write/TRIM worker
FLUSH      -> write/TRIM worker
STOP       -> all workers
```

There is no `lba % worker_count` ownership. LBA can still be used as a cache-affinity hint for read-worker selection, but not as a correctness boundary.

### Backend DSB Integration

Host writes and GC relocation writes allocate through DSB:

```c
dsb_reserve_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
dsb_commit_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
```

The FTL layer may keep multiple `open_dsb` pointers, one per stream. It does not change how DSB chooses members, replaces bad blocks, retires DSBs, or arranges lanes internally.

---

## Mapping Design

### L2P Runtime Table

Create a new runtime map layer:

- `include/ftl/ftl_map.h`
- `src/ftl/ftl_map.c`
- `tests/test_ftl_map.c`

The map layer hides the existing `mapping_ctx` and `taa_ctx` split from the new worker architecture.

```c
enum ftl_map_entry_state {
    FTL_MAP_EMPTY = 0,
    FTL_MAP_PRESENT = 1,
    FTL_MAP_TRIMMED = 2,
};

struct ftl_map_entry {
    _Atomic u64 raw;
};

struct ftl_map_page {
    _Atomic u32 live_count;
    struct ftl_map_entry entries[512];
};

struct ftl_map_ctx {
    u64 total_lbas;
    u32 entries_per_page;
    u64 page_count;
    _Atomic(struct ftl_map_page *) *pages;
    struct ftl_p2l_index p2l;
    bool initialized;
};
```

Entry encoding:

```text
bits  0..55: ppn.raw low bits
bits 56..57: state
bits 58..63: small generation/version counter
```

This keeps lookup to one pointer load and one entry load. The current `union ppn` layout is not changed.

### L2P Update Rules

Only the write/TRIM worker mutates host L2P entries. GC remap completion is also submitted as a mutation message to the write/TRIM worker. That makes L2P/P2L updates single-writer and removes the need for global map locks on host writes.

Reads use:

```c
int ftl_map_lookup(struct ftl_map_ctx *map, u64 lba, union ppn *ppn_out);
```

Write/TRIM use:

```c
int ftl_map_update(struct ftl_map_ctx *map, u64 lba,
                   union ppn new_ppn, union ppn *old_ppn_out);
int ftl_map_trim(struct ftl_map_ctx *map, u64 lba,
                 union ppn *old_ppn_out);
int ftl_map_update_if_equal(struct ftl_map_ctx *map, u64 lba,
                            union ppn expected_old,
                            union ppn new_ppn,
                            bool *updated_out);
```

`ftl_map_update_if_equal()` is used by GC relocation to avoid overwriting a host write that won the race.

### P2L Runtime Index

Create an FTL-owned reverse map that is independent from DSB internals:

```c
struct ftl_p2l_entry {
    u64 ppn_raw;
    u64 lba;
    u32 generation;
    bool valid;
};

struct ftl_p2l_index {
    struct ftl_p2l_entry *entries;
    u64 capacity;
    u64 used;
};
```

Use open addressing with tombstones. Collision handling must be tested because the existing legacy P2L hash can lose entries when two PPNs fold to the same index.

The P2L index is updated only by the mutation worker:

- Write update: remove old PPN, insert new PPN.
- TRIM: remove old PPN.
- GC remap-if-equal success: remove victim PPN, insert relocated PPN.
- GC remap-if-equal skip: remove relocated PPN and mark the just-written relocation page invalid.

This plan does not persist the new P2L index. The current power path remains unchanged.

---

## Mapping Log Design

Create:

- `include/ftl/ftl_map_log.h`
- `src/ftl/ftl_map_log.c`
- `tests/test_ftl_map_log.c`

The mutation log is an in-memory FTL data-path log. It is not a power-loss recovery log in this plan.

```c
enum ftl_map_log_op {
    FTL_MAP_LOG_WRITE = 1,
    FTL_MAP_LOG_TRIM = 2,
    FTL_MAP_LOG_GC_REMAP = 3,
    FTL_MAP_LOG_GC_SKIP = 4,
};

struct ftl_map_log_record {
    u64 seq;
    enum ftl_map_log_op op;
    u64 lba;
    u32 count;
    union ppn old_ppn;
    union ppn new_ppn;
    u32 stream_id;
    u64 dsb_id;
    int status;
};
```

Properties:

- Single producer: write/TRIM mutation worker.
- Multi-reader debug snapshot through a lock-protected copy API.
- Fixed-size ring buffer with lost-record counter.
- Every mapping mutation must emit exactly one log record.
- Existing persistent journal calls remain in their existing paths and are not redesigned here.

---

## TRIM Log Design

Create:

- `include/ftl/ftl_trim_log.h`
- `src/ftl/ftl_trim_log.c`
- `tests/test_ftl_trim_log.c`

The TRIM log stores logical ranges and supports coalescing:

```c
struct ftl_trim_range {
    u64 start_lba;
    u64 end_lba_exclusive;
    u64 seq;
};

struct ftl_trim_log {
    struct ftl_trim_range *ranges;
    u32 capacity;
    u32 count;
    u64 next_seq;
};
```

Initial behavior:

1. A TRIM request is routed to the write/TRIM worker.
2. The worker appends or coalesces the range in `ftl_trim_log`.
3. The worker clears L2P/P2L entries in bounded chunks.
4. Completion is returned only after all affected LBAs are logically unmapped.
5. Existing range-journal behavior is preserved by continuing to call
   `sb_journal_append_range(&ctx->sb, JRNL_OP_TRIM_RANGE, start_lba, 0, page_count, 0)`
   from the mutation worker.

Large-range TRIM is processed cooperatively:

```text
max_trim_pages_per_slice = 4096
```

After each slice, the worker can service queued writes before continuing the TRIM. This keeps TRIM from creating long write-tail latency while preserving completion correctness.

Read workers do not consult the TRIM log in the initial implementation because completion waits for L2P clear. A later lazy-TRIM design can add interval lookup before read completion; that is deliberately outside this plan.

---

## Multi-Stream Design

Create:

- `include/ftl/ftl_stream.h`
- `src/ftl/ftl_stream.c`
- `tests/test_ftl_stream.c`

Streams are FTL placement classes. They let the FTL keep separate open DSBs for different write temperature and purpose.

```c
enum ftl_stream_class {
    FTL_STREAM_DEFAULT = 0,
    FTL_STREAM_SEQ = 1,
    FTL_STREAM_HOT = 2,
    FTL_STREAM_COLD = 3,
    FTL_STREAM_GC = 4,
    FTL_STREAM_COUNT = 5,
};

struct ftl_stream {
    enum ftl_stream_class id;
    struct ftl_data_superblock *open_dsb;
    u64 host_write_pages;
    u64 last_lba;
    u32 sequential_run;
};

struct ftl_stream_mgr {
    struct ftl_stream streams[FTL_STREAM_COUNT];
    u32 max_open_host_streams;
    bool initialized;
};
```

Initial stream selection:

```text
GC relocation             -> FTL_STREAM_GC
host sequential run >= 32 -> FTL_STREAM_SEQ
hot overwrite detected    -> FTL_STREAM_HOT
default random write      -> FTL_STREAM_DEFAULT
```

Cold-stream classification requires host hints or longer history and is not enabled by default. The enum and counters exist so later controller/NVMe directives can feed it without another FTL shape change.

---

## Multi-Open-DSB Design

The current FTL has one `host_open_dsb` and one `gc_open_dsb`. Replace host open state with per-stream open DSBs:

```c
struct ftl_ctx {
    struct ftl_config config;
    struct ftl_map_ctx runtime_map;
    struct ftl_map_log map_log;
    struct ftl_trim_log trim_log;
    struct ftl_stream_mgr stream_mgr;
    struct ftl_data_superblock *gc_open_dsb;
};
```

Write placement:

```c
struct ftl_stream *stream = ftl_stream_select(&ctx->stream_mgr, req);
ret = dsb_reserve_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
```

Limits:

```text
max_open_host_streams = 3 initially
GC stream is separate and not counted against host streams
```

If too many host streams want open DSBs, the least recently written open stream is closed using `dsb_close()`. DSB close/free/retire internals remain owned by DSB code.

---

## Debug/Trace Design

Create:

- `include/ftl/ftl_debug.h`
- `src/ftl/ftl_debug.c`
- `tests/test_ftl_debug.c`

Add structured counters and trace events, not visualization.

Counters:

```c
struct ftl_debug_counters {
    u64 submit_read;
    u64 submit_write;
    u64 submit_trim;
    u64 route_read_worker[16];
    u64 route_write_trim;
    u64 map_lookup_hit;
    u64 map_lookup_miss;
    u64 map_update;
    u64 map_trim;
    u64 p2l_collision;
    u64 trim_ranges_coalesced;
    u64 stream_select[FTL_STREAM_COUNT];
    u64 dsb_reserve_busy;
    u64 backend_submit_busy;
    u64 long_tail_backend_wait;
};
```

Every new subsystem exposes a snapshot function that copies counters without resetting them:

```c
void ftl_debug_snapshot(struct ftl_ctx *ctx,
                        struct ftl_debug_counters *out);
```

No dashboard, charts, JSON exporter, or visualization pipeline is implemented in this plan.

---

## File Structure

Create:

- `include/ftl/ftl_map.h` and `src/ftl/ftl_map.c`: runtime L2P/P2L map API.
- `include/ftl/ftl_map_log.h` and `src/ftl/ftl_map_log.c`: in-memory mutation log.
- `include/ftl/ftl_trim_log.h` and `src/ftl/ftl_trim_log.c`: TRIM range coalescing and slicing.
- `include/ftl/ftl_stream.h` and `src/ftl/ftl_stream.c`: stream classification and per-stream open DSB ownership.
- `include/ftl/ftl_debug.h` and `src/ftl/ftl_debug.c`: debug counters and snapshots.
- `tests/test_ftl_map.c`
- `tests/test_ftl_map_log.c`
- `tests/test_ftl_trim_log.c`
- `tests/test_ftl_stream.c`
- `tests/test_ftl_worker_roles.c`

Modify:

- `include/ftl/ftl.h`: add map/log/trim/stream/debug fields to `struct ftl_ctx`.
- `include/ftl/ftl_worker.h`: replace fixed worker array semantics with role-based frontend workers.
- `src/ftl/ftl.c`: route write/TRIM page operations through new map/stream/log APIs while preserving sync public APIs.
- `src/ftl/ftl_worker.c`: replace LBA hash routing with operation-role routing.
- `src/ftl/gc.c`: submit GC mapping updates through the mutation path or `ftl_map_update_if_equal()`.
- `Makefile`: add new FTL modules and tests.

Do not modify:

- `src/ftl/data_superblock.c` DSB internals.
- `src/ftl/superblock.c` checkpoint/recovery internals.
- Media/HAL/controller layers unless a compile dependency requires an include-only adjustment.

---

## Phase 0: Baseline and Guardrails

### Task 1: Establish DSB-branch baseline

**Files:**
- No source changes.

- [ ] **Step 1: Confirm branch contains DSB interfaces**

Run:

```bash
rg -n "struct ftl_dsb_mgr|backend_sched_init|host_open_dsb|lba % FTL_NUM_WORKERS" include/ftl src/ftl
```

Expected:

```text
include/ftl/data_superblock.h contains struct ftl_dsb_mgr
include/ftl/backend_sched.h contains backend_sched_init
include/ftl/ftl.h contains host_open_dsb
src/ftl/ftl_worker.c contains lba % FTL_NUM_WORKERS
```

- [ ] **Step 2: Run current targeted tests**

Run:

```bash
make build/bin/test_data_superblock
build/bin/test_data_superblock
make build/bin/test_backend_sched
build/bin/test_backend_sched
make build/bin/test_mt_ftl
build/bin/test_mt_ftl
```

Expected: each binary exits 0.

- [ ] **Step 3: Record current worker routing as a regression target**

Create a small note in the PR description or implementation log:

```text
Before refactor, ftl_mt_submit routes worker_id = req->lba % FTL_NUM_WORKERS.
After Phase 1, WRITE/TRIM/FLUSH must route to the mutation worker and READ must route to read workers.
```

- [ ] **Step 4: Commit only if a baseline note file was added**

If no file was changed, no commit is needed.

---

## Phase 1: Replace LBA-hash workers with role-based frontend workers

### Task 2: Add worker-role tests first

**Files:**
- Create: `tests/test_ftl_worker_roles.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing routing test**

Create `tests/test_ftl_worker_roles.c`:

```c
#include "ftl/ftl_worker.h"
#include "ftl/io_queue.h"
#include "common/common.h"
#include <assert.h>
#include <string.h>

static void test_write_trim_do_not_hash_by_lba(void)
{
    struct ftl_mt_ctx ctx;
    struct io_request w1;
    struct io_request w2;

    memset(&ctx, 0, sizeof(ctx));
    memset(&w1, 0, sizeof(w1));
    memset(&w2, 0, sizeof(w2));

    w1.opcode = IO_OP_WRITE;
    w1.lba = 0;
    w2.opcode = IO_OP_WRITE;
    w2.lba = 7;

    assert(ftl_mt_select_worker_for_test(&ctx, &w1) ==
           ftl_mt_select_worker_for_test(&ctx, &w2));

    w1.opcode = IO_OP_TRIM;
    w2.opcode = IO_OP_TRIM;
    w1.lba = 1024;
    w2.lba = 2049;
    assert(ftl_mt_select_worker_for_test(&ctx, &w1) ==
           ftl_mt_select_worker_for_test(&ctx, &w2));
}

int main(void)
{
    test_write_trim_do_not_hash_by_lba();
    return 0;
}
```

Add a test-only selector prototype under `#ifdef HFSSS_TESTING`:

```c
u32 ftl_mt_select_worker_for_test(struct ftl_mt_ctx *ctx,
                                  const struct io_request *req);
```

- [ ] **Step 2: Run and verify failure**

Run:

```bash
make build/bin/test_ftl_worker_roles
```

Expected: compile/link fails because `ftl_mt_select_worker_for_test()` does not exist.

### Task 3: Implement role-based worker metadata

**Files:**
- Modify: `include/ftl/ftl_worker.h`
- Modify: `src/ftl/ftl_worker.c`

- [ ] **Step 1: Replace fixed worker shape in header**

Change `include/ftl/ftl_worker.h` to add:

```c
#define FTL_MAX_READ_WORKERS 16

enum ftl_worker_role {
    FTL_WORKER_WRITE_TRIM = 0,
    FTL_WORKER_READ = 1,
};

struct ftl_mt_config {
    u32 read_worker_count;
};
```

Change `struct ftl_worker` to include:

```c
enum ftl_worker_role role;
```

Change `struct ftl_mt_ctx` to include:

```c
struct ftl_mt_config mt_config;
struct ftl_worker write_trim_worker;
struct ftl_worker read_workers[FTL_MAX_READ_WORKERS];
u32 read_worker_count;
_Atomic u32 next_read_worker;
```

Keep the existing `workers[FTL_NUM_WORKERS]` temporarily only if needed to preserve compilation in the first patch. Remove it by the end of this phase.

- [ ] **Step 2: Implement default config helper**

In `src/ftl/ftl_worker.c`, add:

```c
static u32 ftl_default_read_worker_count(const struct ftl_config *cfg)
{
    u32 n;
    if (!cfg || cfg->channel_count == 0) {
        return 1;
    }
    n = cfg->channel_count / 4;
    if (n == 0) {
        n = 1;
    }
    if (n > FTL_MAX_READ_WORKERS) {
        n = FTL_MAX_READ_WORKERS;
    }
    return n;
}
```

- [ ] **Step 3: Implement worker selector**

In `src/ftl/ftl_worker.c`, add:

```c
static struct ftl_worker *ftl_mt_select_worker(struct ftl_mt_ctx *ctx,
                                               const struct io_request *req)
{
    u32 idx;

    if (!ctx || !req) {
        return NULL;
    }

    switch (req->opcode) {
    case IO_OP_WRITE:
    case IO_OP_TRIM:
    case IO_OP_FLUSH:
        return &ctx->write_trim_worker;
    case IO_OP_READ:
        if (ctx->read_worker_count == 0) {
            return NULL;
        }
        idx = atomic_fetch_add(&ctx->next_read_worker, 1);
        return &ctx->read_workers[idx % ctx->read_worker_count];
    default:
        return &ctx->write_trim_worker;
    }
}

#ifdef HFSSS_TESTING
u32 ftl_mt_select_worker_for_test(struct ftl_mt_ctx *ctx,
                                  const struct io_request *req)
{
    struct ftl_worker *w = ftl_mt_select_worker(ctx, req);
    return w ? w->worker_id : UINT32_MAX;
}
#endif
```

- [ ] **Step 4: Run worker-role test**

Run:

```bash
make build/bin/test_ftl_worker_roles
build/bin/test_ftl_worker_roles
```

Expected: test passes.

### Task 4: Convert lifecycle to role workers

**Files:**
- Modify: `src/ftl/ftl_worker.c`
- Modify: `tests/test_mt_ftl.c`

- [ ] **Step 1: Initialize write/TRIM worker**

Add helper:

```c
static int ftl_worker_init(struct ftl_worker *w, u32 worker_id,
                           enum ftl_worker_role role,
                           struct ftl_ctx *ftl)
{
    int ret;

    memset(w, 0, sizeof(*w));
    w->worker_id = worker_id;
    w->role = role;
    w->ftl = ftl;
    w->running = false;

    ret = io_ring_init(&w->request_ring, sizeof(struct io_request),
                       IO_RING_DEFAULT_CAPACITY);
    if (ret != HFSSS_OK) {
        return ret;
    }
    ret = io_ring_init(&w->completion_ring, sizeof(struct io_completion),
                       IO_RING_DEFAULT_CAPACITY);
    if (ret != HFSSS_OK) {
        io_ring_cleanup(&w->request_ring);
        return ret;
    }
    if (pthread_mutex_init(&w->request_lock, NULL) != 0) {
        io_ring_cleanup(&w->completion_ring);
        io_ring_cleanup(&w->request_ring);
        return HFSSS_ERR_NOMEM;
    }
    if (pthread_cond_init(&w->request_cond, NULL) != 0) {
        pthread_mutex_destroy(&w->request_lock);
        io_ring_cleanup(&w->completion_ring);
        io_ring_cleanup(&w->request_ring);
        return HFSSS_ERR_NOMEM;
    }
    w->request_sync_initialized = true;
    return HFSSS_OK;
}
```

- [ ] **Step 2: Initialize read workers**

In `ftl_mt_init()`:

```c
ctx->read_worker_count = ftl_default_read_worker_count(config);
atomic_store(&ctx->next_read_worker, 0);
ret = ftl_worker_init(&ctx->write_trim_worker, 0,
                      FTL_WORKER_WRITE_TRIM, &ctx->ftl);
```

Then loop:

```c
for (u32 i = 0; i < ctx->read_worker_count; i++) {
    ret = ftl_worker_init(&ctx->read_workers[i], i + 1,
                          FTL_WORKER_READ, &ctx->ftl);
}
```

- [ ] **Step 3: Update start/stop/cleanup loops**

Replace loops over `FTL_NUM_WORKERS` with helper calls over:

```text
write_trim_worker
read_workers[0..read_worker_count)
```

- [ ] **Step 4: Update submit**

Replace `req->lba % FTL_NUM_WORKERS` with:

```c
struct ftl_worker *w = ftl_mt_select_worker(ctx, req);
```

Push to `w->request_ring` and signal `w->request_cond`.

- [ ] **Step 5: Update completion polling**

Poll the write/TRIM worker and all read workers:

```c
if (io_ring_pop(&ctx->write_trim_worker.completion_ring, out)) {
    return true;
}
for (u32 i = 0; i < ctx->read_worker_count; i++) {
    if (io_ring_pop(&ctx->read_workers[i].completion_ring, out)) {
        return true;
    }
}
return false;
```

- [ ] **Step 6: Run tests**

Run:

```bash
build/bin/test_ftl_worker_roles
build/bin/test_mt_ftl
make test
```

Expected: all pass.

- [ ] **Step 7: Commit**

```bash
git add include/ftl/ftl_worker.h src/ftl/ftl_worker.c tests/test_ftl_worker_roles.c Makefile tests/test_mt_ftl.c
git commit -m "refactor(ftl): route frontend IO by operation role"
```

---

## Phase 2: Runtime L2P/P2L Map Layer

### Task 5: Add `ftl_map` unit tests

**Files:**
- Create: `tests/test_ftl_map.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing tests for lookup/update/trim**

Create tests that assert:

```c
ftl_map_init(&map, 4096) == HFSSS_OK;
ftl_map_lookup(&map, 10, &ppn) == HFSSS_ERR_NOENT;
ftl_map_update(&map, 10, ppn_a, &old) == HFSSS_OK;
ftl_map_lookup(&map, 10, &got) == HFSSS_OK && got.raw == ppn_a.raw;
ftl_map_update(&map, 10, ppn_b, &old) == HFSSS_OK && old.raw == ppn_a.raw;
ftl_map_trim(&map, 10, &old) == HFSSS_OK && old.raw == ppn_b.raw;
ftl_map_lookup(&map, 10, &got) == HFSSS_ERR_NOENT;
```

- [ ] **Step 2: Write failing P2L collision test**

Create two PPNs that hash to the same bucket under the new P2L index capacity and assert both reverse lookups succeed after insertion.

- [ ] **Step 3: Run and verify compile failure**

Run:

```bash
make build/bin/test_ftl_map
```

Expected: missing `ftl_map_*` symbols.

### Task 6: Implement `ftl_map`

**Files:**
- Create: `include/ftl/ftl_map.h`
- Create: `src/ftl/ftl_map.c`
- Modify: `Makefile`

- [ ] **Step 1: Add public header**

Use the structures and APIs from the Mapping Design section:

```c
int ftl_map_init(struct ftl_map_ctx *map, u64 total_lbas);
void ftl_map_cleanup(struct ftl_map_ctx *map);
int ftl_map_lookup(struct ftl_map_ctx *map, u64 lba, union ppn *ppn_out);
int ftl_map_update(struct ftl_map_ctx *map, u64 lba,
                   union ppn new_ppn, union ppn *old_ppn_out);
int ftl_map_trim(struct ftl_map_ctx *map, u64 lba,
                 union ppn *old_ppn_out);
int ftl_map_update_if_equal(struct ftl_map_ctx *map, u64 lba,
                            union ppn expected_old,
                            union ppn new_ppn,
                            bool *updated_out);
```

- [ ] **Step 2: Implement map page allocation**

`ftl_map_update()` allocates the target `ftl_map_page` on first write. `ftl_map_lookup()` never allocates.

- [ ] **Step 3: Implement atomic lookup**

Read path:

```c
struct ftl_map_page *page =
    atomic_load_explicit(&map->pages[page_id], memory_order_acquire);
if (!page) {
    return HFSSS_ERR_NOENT;
}
raw = atomic_load_explicit(&page->entries[offset].raw, memory_order_acquire);
```

Return `HFSSS_ERR_NOENT` unless state is `FTL_MAP_PRESENT`.

- [ ] **Step 4: Implement single-writer updates**

Use release stores for entry publication. Because the mutation worker is the only host writer, no compare-exchange is required for normal updates.

- [ ] **Step 5: Implement P2L open addressing**

Use linear probing with tombstones:

```text
EMPTY: stop search
TOMBSTONE: reusable insert slot
VALID && ppn_raw matches: found
VALID && ppn_raw differs: continue
```

- [ ] **Step 6: Run tests**

Run:

```bash
build/bin/test_ftl_map
```

Expected: pass.

- [ ] **Step 7: Commit**

```bash
git add include/ftl/ftl_map.h src/ftl/ftl_map.c tests/test_ftl_map.c Makefile
git commit -m "feat(ftl): add runtime L2P and P2L map layer"
```

### Task 7: Wire `ftl_map` into FTL without changing power paths

**Files:**
- Modify: `include/ftl/ftl.h`
- Modify: `src/ftl/ftl.c`
- Modify: `src/ftl/gc.c`
- Modify: `tests/test_ftl.c`
- Modify: `tests/test_gc_mt.c`

- [ ] **Step 1: Add runtime map field**

In `struct ftl_ctx`:

```c
struct ftl_map_ctx runtime_map;
```

- [ ] **Step 2: Initialize and cleanup runtime map**

In `ftl_init()` after geometry is known:

```c
ret = ftl_map_init(&ctx->runtime_map, config->total_lbas);
```

In `ftl_cleanup()`:

```c
ftl_map_cleanup(&ctx->runtime_map);
```

- [ ] **Step 3: Keep legacy mapping for sync and power paths**

Do not remove `struct mapping_ctx mapping`. Do not change `sb_checkpoint_write_ex()` or `sb_recover_ex()` calls in this phase.

- [ ] **Step 4: Mirror host write/TRIM mutations**

Where host write currently calls `mapping_update()` or `taa_update()`, call `ftl_map_update()` first and keep the existing legacy mapping update second. This provides runtime map coverage without changing persistence behavior.

- [ ] **Step 5: Read path uses runtime map in MT mode**

Change `ftl_read_page_mt_ex()` to call:

```c
ret = ftl_map_lookup(&ctx->runtime_map, lba, &ppn);
```

Keep sync `ftl_read()` on existing `mapping_ctx` until the public sync path is converted in a later phase.

- [ ] **Step 6: GC remap uses conditional update**

In GC relocation completion path:

```c
ret = ftl_map_update_if_equal(&ctx->runtime_map, lba,
                              src_ppn, dst_ppn, &updated);
```

Then mirror success into existing `taa_update_if_equal()` or `mapping_update()` exactly as current code expects.

- [ ] **Step 7: Run tests**

Run:

```bash
build/bin/test_ftl_map
build/bin/test_ftl
build/bin/test_gc_mt
make test
```

Expected: all pass.

- [ ] **Step 8: Commit**

```bash
git add include/ftl/ftl.h src/ftl/ftl.c src/ftl/gc.c tests/test_ftl.c tests/test_gc_mt.c
git commit -m "feat(ftl): wire runtime map into MT data path"
```

---

## Phase 3: Mapping and TRIM Logs

### Task 8: Implement mutation map log

**Files:**
- Create: `include/ftl/ftl_map_log.h`
- Create: `src/ftl/ftl_map_log.c`
- Create: `tests/test_ftl_map_log.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing ring tests**

Tests:

```c
ftl_map_log_init(&log, 4) == HFSSS_OK;
append records with seq 1..5;
snapshot returns the newest 4 records;
lost_count == 1;
records are ordered by seq ascending in snapshot output;
```

- [ ] **Step 2: Implement fixed-size ring**

Use one lock for snapshot and append. The producer is single-threaded, but lock keeps debug readers simple and safe.

- [ ] **Step 3: Emit log records from write/TRIM/GC map mutations**

In `src/ftl/ftl.c`, after each successful runtime map mutation, append:

```c
FTL_MAP_LOG_WRITE
FTL_MAP_LOG_TRIM
FTL_MAP_LOG_GC_REMAP
FTL_MAP_LOG_GC_SKIP
```

- [ ] **Step 4: Run tests**

Run:

```bash
build/bin/test_ftl_map_log
build/bin/test_ftl
build/bin/test_gc_mt
```

Expected: pass.

- [ ] **Step 5: Commit**

```bash
git add include/ftl/ftl_map_log.h src/ftl/ftl_map_log.c tests/test_ftl_map_log.c Makefile src/ftl/ftl.c src/ftl/gc.c
git commit -m "feat(ftl): add in-memory mapping mutation log"
```

### Task 9: Implement TRIM range log and sliced processing

**Files:**
- Create: `include/ftl/ftl_trim_log.h`
- Create: `src/ftl/ftl_trim_log.c`
- Create: `tests/test_ftl_trim_log.c`
- Modify: `src/ftl/ftl_worker.c`
- Modify: `src/ftl/ftl.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing coalescing tests**

Test cases:

```text
append [100, 120) then [120, 140) -> one range [100, 140)
append [200, 220) then [210, 230) -> one range [200, 230)
append [300, 320) then [330, 340) -> two ranges
```

- [ ] **Step 2: Implement `ftl_trim_log_append()`**

Maintain sorted ranges by `start_lba`. Coalesce overlapping and adjacent ranges.

- [ ] **Step 3: Add sliced TRIM worker loop**

When a TRIM request has more than 4096 pages:

```c
while (remaining > 0) {
    slice = min(remaining, 4096);
    clear slice through ftl_map_trim();
    mirror existing mapping/TAA trim behavior;
    remaining -= slice;
    service one queued WRITE if present before continuing;
}
```

This keeps long TRIM from monopolizing the mutation worker.

- [ ] **Step 4: Preserve completion correctness**

The completion for the TRIM request is pushed only after all slices are logically unmapped.

- [ ] **Step 5: Run tests**

Run:

```bash
build/bin/test_ftl_trim_log
build/bin/test_dsm
build/bin/test_mt_ftl
make test
```

Expected: pass.

- [ ] **Step 6: Commit**

```bash
git add include/ftl/ftl_trim_log.h src/ftl/ftl_trim_log.c tests/test_ftl_trim_log.c Makefile src/ftl/ftl_worker.c src/ftl/ftl.c
git commit -m "feat(ftl): add coalesced TRIM log and sliced trim processing"
```

---

## Phase 4: Multi-Stream and Multi-Open DSB

### Task 10: Add stream manager

**Files:**
- Create: `include/ftl/ftl_stream.h`
- Create: `src/ftl/ftl_stream.c`
- Create: `tests/test_ftl_stream.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing stream selection tests**

Tests:

```c
ftl_stream_select_write(&mgr, 100, false) == FTL_STREAM_DEFAULT;
after 32 sequential LBAs, stream == FTL_STREAM_SEQ;
overwrite of recently written LBA maps to FTL_STREAM_HOT;
GC requests map to FTL_STREAM_GC;
```

- [ ] **Step 2: Implement stream manager**

Use the structures from Multi-Stream Design. Keep history small:

```text
last_lba
sequential_run
small overwrite bloom/hash table with 4096 slots
```

- [ ] **Step 3: Run stream tests**

Run:

```bash
build/bin/test_ftl_stream
```

Expected: pass.

- [ ] **Step 4: Commit**

```bash
git add include/ftl/ftl_stream.h src/ftl/ftl_stream.c tests/test_ftl_stream.c Makefile
git commit -m "feat(ftl): add stream classification manager"
```

### Task 11: Replace single host open DSB with per-stream open DSB

**Files:**
- Modify: `include/ftl/ftl.h`
- Modify: `src/ftl/ftl.c`
- Modify: `tests/test_data_superblock.c`
- Modify: `tests/test_ftl.c`

- [ ] **Step 1: Add stream manager to `ftl_ctx`**

```c
struct ftl_stream_mgr stream_mgr;
```

Keep `gc_open_dsb` as a separate field.

- [ ] **Step 2: Replace host write DSB pointer usage**

Change host write placement from:

```c
dsb_reserve_write(&ctx->dsb_mgr, &ctx->host_open_dsb, &target);
```

to:

```c
struct ftl_stream *stream =
    ftl_stream_select_host_write(&ctx->stream_mgr, lba, had_old);
dsb_reserve_write(&ctx->dsb_mgr, &stream->open_dsb, &target);
```

- [ ] **Step 3: Enforce open host stream limit**

If a selected stream needs an open DSB and `open_host_stream_count >= max_open_host_streams`, close the least recently used host stream DSB:

```c
dsb_close(&ctx->dsb_mgr, victim_stream->open_dsb);
victim_stream->open_dsb = NULL;
```

- [ ] **Step 4: Keep GC stream separate**

GC relocation still uses:

```c
dsb_reserve_write(&ctx->dsb_mgr, &ctx->gc_open_dsb, &target);
```

Do not route GC through host stream throttling.

- [ ] **Step 5: Add tests**

Add assertions:

```text
sequential writes reuse FTL_STREAM_SEQ open DSB
random writes use FTL_STREAM_DEFAULT open DSB
hot overwrite uses FTL_STREAM_HOT open DSB
open host stream count never exceeds max_open_host_streams
GC open DSB is not counted as host open stream
```

- [ ] **Step 6: Run tests**

Run:

```bash
build/bin/test_ftl_stream
build/bin/test_data_superblock
build/bin/test_ftl
build/bin/test_gc_mt
make test
```

Expected: pass.

- [ ] **Step 7: Commit**

```bash
git add include/ftl/ftl.h src/ftl/ftl.c tests/test_data_superblock.c tests/test_ftl.c tests/test_gc_mt.c
git commit -m "feat(ftl): place host writes through per-stream open DSBs"
```

---

## Phase 5: Backend Scheduler Execution Integration

### Task 12: Add FTL backend execution wrapper

**Files:**
- Create: `include/ftl/ftl_backend_exec.h`
- Create: `src/ftl/ftl_backend_exec.c`
- Create: `tests/test_ftl_backend_exec.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing backend execution tests**

Test:

```text
submit read op with PPN channel 0 -> completion status OK
submit program op with PPN channel 1 -> completion status OK
submit op to invalid channel -> HFSSS_ERR_INVAL
backend group waits until all submitted ops complete
```

- [ ] **Step 2: Implement wrapper API**

```c
int ftl_backend_submit_read(struct ftl_ctx *ctx, union ppn ppn,
                            void *data, void *spare,
                            enum ftl_backend_priority prio);
int ftl_backend_submit_program(struct ftl_ctx *ctx, union ppn ppn,
                               const void *data, void *spare,
                               enum ftl_backend_priority prio);
int ftl_backend_submit_erase(struct ftl_ctx *ctx, union ppn ppn,
                             enum ftl_backend_priority prio);
```

The backend scheduler worker invokes a completion callback that calls the existing HAL sync operation inside the channel worker thread.

- [ ] **Step 3: Route MT reads through backend wrapper**

In `ftl_read_page_mt_ex()`, replace direct `hal_nand_read_sync()` with `ftl_backend_submit_read()` and wait for the operation group.

- [ ] **Step 4: Route MT host writes through backend wrapper**

In `ftl_write_page_mt_ex()`, replace direct `hal_nand_program_sync()` with `ftl_backend_submit_program()`.

- [ ] **Step 5: Leave sync public APIs unchanged initially**

`ftl_read()` and `ftl_write()` may continue their existing sync HAL calls until a later phase. This limits blast radius and keeps legacy tests stable.

- [ ] **Step 6: Run tests**

Run:

```bash
build/bin/test_backend_sched
build/bin/test_ftl_backend_exec
build/bin/test_mt_ftl
build/bin/test_data_superblock
make test
```

Expected: pass.

- [ ] **Step 7: Commit**

```bash
git add include/ftl/ftl_backend_exec.h src/ftl/ftl_backend_exec.c tests/test_ftl_backend_exec.c Makefile src/ftl/ftl.c
git commit -m "feat(ftl): execute MT NAND IO through backend scheduler"
```

---

## Phase 6: Debug Counters and Trace Hooks

### Task 13: Add FTL debug counters

**Files:**
- Create: `include/ftl/ftl_debug.h`
- Create: `src/ftl/ftl_debug.c`
- Create: `tests/test_ftl_debug.c`
- Modify: `include/ftl/ftl.h`
- Modify: `src/ftl/ftl_worker.c`
- Modify: `src/ftl/ftl.c`
- Modify: `src/ftl/ftl_map.c`
- Modify: `src/ftl/ftl_trim_log.c`
- Modify: `src/ftl/ftl_stream.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing snapshot test**

Test:

```c
struct ftl_debug_counters before;
struct ftl_debug_counters after;
ftl_debug_snapshot(&ctx.ftl, &before);
submit one write and one read;
ftl_debug_snapshot(&ctx.ftl, &after);
assert(after.submit_write == before.submit_write + 1);
assert(after.submit_read == before.submit_read + 1);
```

- [ ] **Step 2: Implement counters**

Use `_Atomic u64` inside `struct ftl_debug_state`. Snapshot copies each counter with relaxed loads.

- [ ] **Step 3: Add counter increments**

Increment counters at:

```text
ftl_mt_submit route decision
map lookup hit/miss
map update/trim
P2L collision
trim coalesce
stream select
DSB reserve busy
backend submit busy
backend wait above threshold
```

- [ ] **Step 4: Add trace messages for long-tail investigation**

Use existing trace/log infrastructure. Messages must include:

```text
op, lba, stream_id, dsb_id, ppn, queue_depth, wait_ns, status
```

- [ ] **Step 5: Run tests**

Run:

```bash
build/bin/test_ftl_debug
build/bin/test_ftl_worker_roles
build/bin/test_mt_ftl
make test
```

Expected: pass.

- [ ] **Step 6: Commit**

```bash
git add include/ftl/ftl_debug.h src/ftl/ftl_debug.c tests/test_ftl_debug.c Makefile include/ftl/ftl.h src/ftl/ftl_worker.c src/ftl/ftl.c src/ftl/ftl_map.c src/ftl/ftl_trim_log.c src/ftl/ftl_stream.c
git commit -m "feat(ftl): add debug counters for routing mapping trim and DSB placement"
```

---

## Phase 7: Cleanup, Compatibility, and Coverage

### Task 14: Remove old LBA-hash worker remnants

**Files:**
- Modify: `include/ftl/ftl_worker.h`
- Modify: `src/ftl/ftl_worker.c`
- Modify: `tests/test_ftl_worker_roles.c`

- [ ] **Step 1: Delete `FTL_NUM_WORKERS` correctness semantics**

If the macro remains for compatibility, rename its meaning:

```c
#define FTL_DEFAULT_READ_WORKERS 4
```

No code may route by `req->lba % FTL_NUM_WORKERS`.

- [ ] **Step 2: Add grep-based regression test command to plan evidence**

Run:

```bash
rg -n "lba % FTL_NUM_WORKERS|req->lba %|worker_id = req->lba" include/ftl src/ftl tests
```

Expected: no matches except historical comments in docs.

- [ ] **Step 3: Run tests**

Run:

```bash
build/bin/test_ftl_worker_roles
build/bin/test_mt_ftl
make test
```

Expected: pass.

- [ ] **Step 4: Commit**

```bash
git add include/ftl/ftl_worker.h src/ftl/ftl_worker.c tests/test_ftl_worker_roles.c
git commit -m "refactor(ftl): remove LBA-hash worker ownership remnants"
```

### Task 15: Coverage and final validation

**Files:**
- No required source changes unless tests expose gaps.

- [ ] **Step 1: Run focused FTL suite**

Run:

```bash
build/bin/test_ftl_map
build/bin/test_ftl_map_log
build/bin/test_ftl_trim_log
build/bin/test_ftl_stream
build/bin/test_ftl_worker_roles
build/bin/test_ftl_backend_exec
build/bin/test_ftl_debug
build/bin/test_data_superblock
build/bin/test_backend_sched
build/bin/test_mt_ftl
build/bin/test_gc_mt
```

Expected: all exit 0.

- [ ] **Step 2: Run full suite**

Run:

```bash
make test
```

Expected: exit 0.

- [ ] **Step 3: Run coverage**

Run:

```bash
make coverage-clean
make coverage-ut
bash scripts/coverage/ratchet_check.sh
```

Expected:

```text
make coverage-ut exits 0
ratchet check passes
FTL-related new modules have targeted unit coverage
overall line coverage stays at or above the existing 85% target
```

- [ ] **Step 4: Run static whitespace check**

Run:

```bash
git diff --check
```

Expected: no output and exit 0.

- [ ] **Step 5: Final commit if tests were added after cleanup**

```bash
git add tests Makefile
git commit -m "test(ftl): cover single-core mutation and read-worker split"
```

---

## Risks and Mitigations

### Risk: Runtime map diverges from legacy mapping

Mitigation: During this plan, mirror updates into both `ftl_map_ctx` and existing `mapping_ctx`/`taa_ctx`. Add tests that compare lookup results after writes, overwrites, TRIM, and GC relocation.

### Risk: Single write/TRIM worker becomes a bottleneck

Mitigation: The worker owns metadata mutation only. NAND program/erase/read work is pushed to backend channel workers. Large TRIM is sliced to prevent mutation-worker monopolization.

### Risk: Read sees stale mapping during overwrite

Mitigation: Publish new map entry only after program succeeds. Old PPN remains valid until the mutation worker completes the map update, then old PPN is invalidated. Read either sees old valid data or new valid data.

### Risk: GC remap races host overwrite

Mitigation: GC uses `ftl_map_update_if_equal()` with expected victim PPN. If host overwrite already changed the LBA, GC relocation is discarded and the relocated page is marked invalid.

### Risk: Multi-stream opens too many DSBs

Mitigation: `max_open_host_streams` defaults to 3. LRU host stream DSB is closed when the limit is reached. GC DSB remains separate.

---

## Completion Criteria

The refactor is complete when:

1. `ftl_mt_submit()` no longer routes by `LBA % worker_count`.
2. WRITE/TRIM/FLUSH are handled by the mutation worker.
3. READ is handled by configurable read workers.
4. MT host writes reserve/commit through per-stream open DSBs.
5. Runtime L2P/P2L updates are covered by unit tests.
6. Mapping mutation log records write, trim, GC remap, and GC skip events.
7. TRIM range log coalesces adjacent/overlapping ranges and processes large ranges in slices.
8. Debug counters expose routing, mapping, TRIM, stream, DSB, and backend wait events.
9. No DSB internal bad-block/layout/retire logic is modified.
10. No checkpoint/recovery/power-cycle logic is modified.
11. `make test` passes.
12. `make coverage-ut` passes and ratchet stays green.
