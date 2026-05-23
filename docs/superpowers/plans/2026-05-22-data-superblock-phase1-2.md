# Data Superblock Phase 1-2 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Implement the first executable slice of the Data Superblock design: metadata-only DSB management plus a channel-threaded backend scheduler with focused unit coverage.

**Architecture:** Keep host write placement, GC relocation, checkpoint format, and parity behavior unchanged in this slice. Add DSB ownership metadata to physical blocks, a new DSB manager that allocates groups across full backend lanes, and a scheduler that creates one pthread-backed worker per channel with priority queues and admission counters. Tests prove the new components work without changing the existing FTL data path.

**Tech Stack:** C11, pthreads, repository mutex/condvar primitives, GNU Make test binaries, lcov/genhtml coverage through `make coverage-ut`.

**Spec reference:** `docs/superpowers/specs/2026-05-22-data-superblock-design.md`

---

## File Structure

**Files to create:**
- `include/ftl/data_superblock.h` — public internal DSB structs and manager API.
- `src/ftl/data_superblock.c` — DSB list management, lane allocation, state transitions, victim scoring, and invalid accounting.
- `include/ftl/backend_sched.h` — backend scheduler operation types, priority classes, group barrier, counters, and API.
- `src/ftl/backend_sched.c` — channel worker threads, priority queues, inflight admission, completion, and cleanup.
- `tests/test_data_superblock.c` — DSB manager unit coverage.
- `tests/test_backend_sched.c` — scheduler unit coverage.

**Files to modify:**
- `include/ftl/block.h` — add `dsb_id`, `dsb_member`, and `block_alloc_for_lane()`.
- `src/ftl/block.c` — initialize/reset DSB ownership and implement full-lane allocation from existing free shards.
- `include/ftl/ftl.h` — include new headers and add `backend_sched`, `dsb_mgr`, `host_open_dsb`, and `gc_open_dsb`.
- `src/ftl/ftl.c` — initialize and cleanup backend scheduler and DSB manager, without routing host I/O through them yet.
- `Makefile` — add new source files through existing wildcards and add two test binaries to normal and coverage builds.

---

## Task 1: Block Ownership and Full-Lane Allocation

**Files:**
- Modify: `include/ftl/block.h`
- Modify: `src/ftl/block.c`
- Test: `tests/test_data_superblock.c`

- [ ] **Step 1: Write failing ownership/allocation tests**

Create `tests/test_data_superblock.c` with assertions that:

```c
struct block_desc *b = block_alloc_for_lane(&mgr, 1, 0, 1, 0);
TEST_ASSERT(b != NULL, "lane allocation returns a block");
TEST_ASSERT(b->channel == 1, "allocated block channel matches lane");
TEST_ASSERT(b->chip == 0, "allocated block chip matches lane");
TEST_ASSERT(b->die == 1, "allocated block die matches lane");
TEST_ASSERT(b->plane == 0, "allocated block plane matches lane");
TEST_ASSERT(b->dsb_id == 0, "newly allocated block has no DSB owner");
TEST_ASSERT(b->dsb_member == 0, "newly allocated block owner member is zero");
```

- [ ] **Step 2: Verify RED**

Run: `make build/bin/test_data_superblock`

Expected: FAIL because `block_alloc_for_lane`, `dsb_id`, and `dsb_member` are not defined.

- [ ] **Step 3: Add minimal ownership fields and lane allocator**

Add to `struct block_desc`:

```c
u64 dsb_id;
u32 dsb_member;
```

Add to `include/ftl/block.h`:

```c
struct block_desc *block_alloc_for_lane(struct block_mgr *mgr,
                                        u32 channel,
                                        u32 chip,
                                        u32 die,
                                        u32 plane);
```

Implement `block_alloc_for_lane()` by locking the `(channel, plane)` free shard, scanning for a FREE block with matching `chip` and `die`, removing it, marking it OPEN, clearing page counters and DSB ownership, then adding it to `open_list`.

- [ ] **Step 4: Verify GREEN**

Run: `make build/bin/test_data_superblock && build/bin/test_data_superblock`

Expected: PASS for lane allocation and ownership defaults.

---

## Task 2: Metadata-Only DSB Manager

**Files:**
- Create: `include/ftl/data_superblock.h`
- Create: `src/ftl/data_superblock.c`
- Modify: `Makefile`
- Test: `tests/test_data_superblock.c`

- [ ] **Step 1: Extend failing DSB manager tests**

Add tests that call:

```c
struct ftl_dsb_mgr mgr;
rc = dsb_mgr_init(&mgr, &cfg, &block_mgr);
TEST_ASSERT(rc == HFSSS_OK, "dsb_mgr_init succeeds");
TEST_ASSERT(mgr.enabled == true, "DSB manager enabled by default");
TEST_ASSERT(mgr.target_width == 8, "target width follows lane count");
TEST_ASSERT(mgr.min_width == 8, "min width follows small-device lane count");

struct ftl_data_superblock *dsb = dsb_alloc_open(&mgr);
TEST_ASSERT(dsb != NULL, "dsb_alloc_open returns a group");
TEST_ASSERT(dsb->state == FTL_DSB_OPEN, "allocated DSB is OPEN");
TEST_ASSERT(dsb->member_count == 8, "DSB has one member per lane");
TEST_ASSERT(dsb->members[0].block->dsb_id == dsb->id, "member block records DSB id");

TEST_ASSERT(dsb_close(&mgr, dsb) == HFSSS_OK, "close succeeds");
TEST_ASSERT(dsb_mark_gc(&mgr, dsb) == HFSSS_OK, "mark GC succeeds");
TEST_ASSERT(dsb_free(&mgr, dsb) == HFSSS_OK, "free succeeds");
TEST_ASSERT(dsb->state == FTL_DSB_FREE, "freed DSB returns to FREE");
```

- [ ] **Step 2: Verify RED**

Run: `make build/bin/test_data_superblock`

Expected: FAIL because DSB manager API is missing.

- [ ] **Step 3: Implement DSB structs and transitions**

Implement the spec API:

```c
int dsb_mgr_init(struct ftl_dsb_mgr *mgr, struct ftl_config *cfg,
                 struct block_mgr *block_mgr);
void dsb_mgr_cleanup(struct ftl_dsb_mgr *mgr);
struct ftl_data_superblock *dsb_alloc_open(struct ftl_dsb_mgr *mgr);
int dsb_close(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb);
int dsb_mark_gc(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb);
int dsb_free(struct ftl_dsb_mgr *mgr, struct ftl_data_superblock *dsb);
struct ftl_data_superblock *dsb_find_victim(struct ftl_dsb_mgr *mgr,
                                            enum gc_policy policy);
int dsb_mark_ppn_invalid(struct ftl_dsb_mgr *mgr, union ppn ppn);
```

- [ ] **Step 4: Verify GREEN**

Run: `make build/bin/test_data_superblock && build/bin/test_data_superblock`

Expected: all DSB manager tests pass.

---

## Task 3: Backend Scheduler Core

**Files:**
- Create: `include/ftl/backend_sched.h`
- Create: `src/ftl/backend_sched.c`
- Modify: `Makefile`
- Test: `tests/test_backend_sched.c`

- [ ] **Step 1: Write failing scheduler tests**

Create `tests/test_backend_sched.c` with tests that verify:

```c
rc = backend_sched_init(&sched, &cfg);
TEST_ASSERT(rc == HFSSS_OK, "backend scheduler initializes");
TEST_ASSERT(sched.channel_count == 16, "scheduler records 16 channels");
TEST_ASSERT(sched.channel_thread_count == 16, "scheduler creates one worker per channel");
TEST_ASSERT(sched.max_gc_erase_inflight == 16, "default erase inflight matches channel count");
```

Add a cross-channel concurrency test where two completion callbacks on different channels wait on a `pthread_barrier_t`. Both must reach the barrier before either completes, proving the operations ran on separate worker threads.

Add a same-channel ordering test where two submitted operations complete in sequence order.

- [ ] **Step 2: Verify RED**

Run: `make build/bin/test_backend_sched`

Expected: FAIL because backend scheduler API is missing.

- [ ] **Step 3: Implement scheduler API**

Implement:

```c
int backend_sched_init(struct ftl_backend_sched *sched,
                       const struct ftl_config *cfg);
void backend_sched_cleanup(struct ftl_backend_sched *sched);
int backend_sched_submit(struct ftl_backend_sched *sched,
                         struct ftl_backend_op *op);
void backend_sched_wait_group(struct ftl_backend_group *group);
```

Each channel owns one pthread, a mutex, a condvar, and six FIFO priority queues. `backend_sched_submit()` routes by `op->ppn.bits.channel`, enforces global and GC inflight limits, increments an optional group barrier, and wakes the owning worker. The worker picks the highest-priority available op, invokes `op->complete(op, HFSSS_OK)`, decrements counters, updates optional group completion, and waits again.

- [ ] **Step 4: Verify GREEN**

Run: `make build/bin/test_backend_sched && build/bin/test_backend_sched`

Expected: all scheduler tests pass.

---

## Task 4: FTL Context Wiring Without Data-Path Routing

**Files:**
- Modify: `include/ftl/ftl.h`
- Modify: `src/ftl/ftl.c`
- Test: `tests/test_ftl.c`

- [ ] **Step 1: Write failing FTL wiring assertions**

Add assertions to an existing FTL initialization test:

```c
TEST_ASSERT(ctx.backend_sched.channel_thread_count == ctx.config.channel_count,
            "FTL initializes backend scheduler per channel");
TEST_ASSERT(ctx.dsb_mgr.enabled == true,
            "FTL initializes DSB manager");
```

- [ ] **Step 2: Verify RED**

Run: `make build/bin/test_ftl && build/bin/test_ftl`

Expected: FAIL because `struct ftl_ctx` has no backend scheduler or DSB manager.

- [ ] **Step 3: Wire init/cleanup**

Add to `struct ftl_ctx`:

```c
struct ftl_backend_sched backend_sched;
struct ftl_dsb_mgr dsb_mgr;
struct ftl_data_superblock *host_open_dsb;
struct ftl_data_superblock *gc_open_dsb;
```

In `ftl_init()`, initialize scheduler first and DSB manager second. In `ftl_cleanup()`, clean up DSB manager before block manager and clean up scheduler before returning.

- [ ] **Step 4: Verify GREEN**

Run: `make build/bin/test_ftl && build/bin/test_ftl`

Expected: existing FTL tests pass with the new initialized fields.

---

## Task 5: Coverage Verification

**Files:**
- Read: `build-cov/coverage/ut.info`
- Read: `build-cov/coverage/ut/index.html`

- [ ] **Step 1: Run focused tests**

Run:

```bash
make build/bin/test_data_superblock build/bin/test_backend_sched build/bin/test_ftl
build/bin/test_data_superblock
build/bin/test_backend_sched
build/bin/test_ftl
```

Expected: all three test binaries exit 0.

- [ ] **Step 2: Run full unit suite**

Run: `make test`

Expected: existing full test suite remains green.

- [ ] **Step 3: Run UT coverage**

Run: `make coverage-ut`

Expected: `build-cov/coverage/ut/index.html` is generated and line coverage remains at or above the existing 85% target.

- [ ] **Step 4: Check ratchet**

Run: `bash scripts/coverage/ratchet_check.sh`

Expected: no coverage metric regresses beyond the configured floor.

---

## Deferred Phases

Phase 3 host write placement, Phase 4 DSB-aware invalidation/TRIM, Phase 5 DSB-aware GC, Phase 6 checkpoint v2, and Phase 7 RAID parity require separate TDD slices. They depend on this plan's DSB ownership, manager transitions, and backend scheduler.
