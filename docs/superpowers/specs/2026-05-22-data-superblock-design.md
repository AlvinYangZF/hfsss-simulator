# Data Superblock FTL Design

**Date:** 2026-05-22
**Status:** Design spec
**Target area:** FTL block allocation, write placement, GC, persistence, TRIM semantics

## 1. Purpose

Introduce a data superblock abstraction for the FTL data path.

The current simulator models physical blocks accurately enough for basic FTL
behavior, but its data placement unit is one physical NAND block at a time.
Real enterprise SSDs usually organize multiple physical blocks across channels,
chips, dies, and planes into a parallel erase/write group. This group is often
called a data superblock, block group, or stripe. It lets the controller issue
parallel operations across backend resources and reason about GC at the same
granularity as placement.

This design adds that missing layer while preserving the existing page-level PPN
mapping and HAL APIs for the first implementation.

## 2. Current State

Current data placement:

```text
CWB[channel, plane] -> one physical block -> one page cursor
GC victim           -> one physical block
reclaim unit        -> one physical block
L2P value           -> exact physical page PPN
```

Current concurrency:

- Free block lists are sharded by `(channel, plane)`.
- Current write blocks are keyed by `(channel, plane)`.
- Multi-threaded I/O uses FTL workers, TAA, and the die dispatcher.
- Free-list initialization interleaves dies to reduce initial die contention.

Current limitation:

- There is no data-path superblock/stripe abstraction.
- GC chooses and reclaims single blocks, not parallel block groups.
- Sequential writes do not intentionally stripe across a 32-die or 64-die
  backend unit.
- The existing `superblock_ctx` is a metadata persistence structure, not a data
  placement structure.

## 3. Terminology

### Metadata Superblock

The existing `struct superblock_ctx` in `include/ftl/superblock.h`.

It stores FTL checkpoint and journal data in reserved NAND blocks. It must keep
the existing name and scope.

### Data Superblock

A new FTL data-placement group composed of multiple physical NAND blocks. Each
member block should sit on a distinct backend lane when possible.

Use `data_superblock` in design text and `dsb` as the short code prefix.

### Lane

A backend placement lane for one data superblock member.

The first implementation defines a lane as:

```text
(channel, chip, die, plane)
```

This is wider than the current `(channel, plane)` allocator shard and lets a
single data superblock span realistic backend parallelism.

### Stripe Row

The set of pages with the same page index across all active members in one data
superblock.

Example:

```text
row 0: member0.page0, member1.page0, ..., memberN.page0
row 1: member0.page1, member1.page1, ..., memberN.page1
```

## 4. Goals

1. Add a data superblock manager above the physical block manager.
2. Keep the existing physical block manager as the owner of physical block
   lifecycle.
3. Change host write placement from single-block CWB to data-superblock stripe
   placement.
4. Change GC victim selection from single physical block to data superblock.
5. Preserve page-level L2P and PPN semantics so read path changes stay small.
6. Define persistence for L2P, data superblock metadata, TRIM, and future parity
   state.
7. Define future RAID parity support without implementing parity in the first
   feature slice.
8. Keep current public NVMe, NBD, and virtio observable TRIM behavior stable.

## 5. Non-Goals

1. Do not rename or repurpose the existing metadata `superblock_ctx`.
2. Do not require HAL multi-plane or multi-die batch commands in the first
   implementation.
3. Do not add RAID reconstruction in the first implementation.
4. Do not change the PPN bit layout in the first implementation.
5. Do not change host-visible read-after-trim behavior:
   - internal direct API can observe `HFSSS_ERR_NOENT`
   - NBD/QEMU host path returns zeroes for unmapped LBAs

## 6. Architecture Overview

Add a new layer between `block_mgr` and FTL write/GC logic:

```text
                    +-------------------------+
                    | mapping_ctx / TAA       |
                    | LBA -> exact PPN        |
                    +------------+------------+
                                 |
                                 v
                    +-------------------------+
                    | data_superblock_mgr     |
                    | group allocation,       |
                    | stripe cursor,          |
                    | group victim selection  |
                    +------------+------------+
                                 |
                                 v
                    +-------------------------+
                    | block_mgr               |
                    | physical block state    |
                    | FREE/OPEN/CLOSED/GC/... |
                    +-------------------------+
```

The data superblock manager owns group state. The physical block manager still
owns individual physical block state, counts, and bad/reserved block exclusion.

The L2P table remains authoritative for whether a logical page is live and where
it lives physically.

### 6.1 Backend Parallelism Model

The controller simulator must model backend hardware parallelism explicitly.
Data superblocks express which physical blocks can be operated on in parallel;
a backend scheduler decides when those operations are actually issued.

The first DSB implementation adds a channel-oriented scheduler:

```c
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
};

struct ftl_backend_op {
    enum ftl_backend_op_type type;
    enum ftl_backend_priority priority;
    union ppn ppn;
    void *data;
    void *spare;
    void (*complete)(struct ftl_backend_op *op, int status);
    void *opaque;
};

struct ftl_channel_worker {
    u32 channel;
    pthread_t thread;
    struct op_queue pending;
    struct completion_heap completions;
    struct lane_busy_table lane_busy;
    struct mutex lock;
    struct condvar cv;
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
};
```

Default scheduler configuration:

```text
channel_thread_count     = channel_count
max_backend_ops_inflight = channel_count * dies_per_channel * planes_per_die
max_gc_ops_inflight      = max(1, max_backend_ops_inflight / 4)
max_gc_erase_inflight    = channel_count
max_erase_per_channel    = 1
max_ops_per_die          = 1
```

For a 16-channel configuration, the simulator creates 16 channel workers. Each
worker models an independent hardware channel engine. Commands on different
channels can run concurrently. Commands on the same channel are issued through
that channel worker, so channel bus usage remains serialized while NAND array
busy time can overlap across distinct dies and planes on that channel.

The scheduler enforces:

1. Per-channel admission through the owning channel worker.
2. Per-die mutual exclusion with `max_ops_per_die == 1` by default.
3. Global inflight limits to prevent unbounded backend work.
4. GC-specific limits so relocation and erase cannot starve host I/O.
5. Operation priority:
   `HOST_READ > HOST_WRITE > GC_RELOCATE_READ > GC_RELOCATE_WRITE > GC_ERASE > BACKGROUND`.

The existing HAL APIs remain usable by having each channel worker call the
single-operation HAL entry points. The scheduler provides parallelism by running
multiple channel workers and by routing operations to the correct worker from
the PPN channel field. HAL batch commands are an optimization for a later phase,
not a requirement for the first DSB implementation.

All NAND data-path read, program, erase, and GC relocation operations must route
through this scheduler once the DSB feature is enabled. Direct synchronous HAL
calls are allowed only for initialization, teardown, and explicitly documented
metadata persistence paths. This keeps host I/O, GC, TRIM-triggered cleanup, and
sanitize erase behavior under the same channel-parallel simulation model.

## 7. Data Structures

### 7.1 Data Superblock State

```c
enum ftl_dsb_state {
    FTL_DSB_FREE = 0,
    FTL_DSB_OPEN = 1,
    FTL_DSB_CLOSED = 2,
    FTL_DSB_GC = 3,
    FTL_DSB_ERASING = 4,
    FTL_DSB_RETIRED = 5,
};
```

State transitions:

```text
FREE -> OPEN -> CLOSED -> GC -> ERASING -> FREE
                         \       \          \
                          \       \          -> RETIRED
                           \       -> RETIRED
                            -> RETIRED

GC -> CLOSED   when relocation aborts without data loss
```

`FTL_DSB_ERASING` means all live mappings have already been relocated or
invalidated and the group is waiting for member block erase completions. Once a
DSB enters `ERASING`, it cannot return to `CLOSED` because no valid L2P entries
are allowed to point into the victim group.

### 7.2 Data Superblock Member

```c
#define FTL_DSB_MAX_MEMBERS 64

struct ftl_dsb_member {
    struct block_desc *block;
    u32 lane_id;
    u32 channel;
    u32 chip;
    u32 die;
    u32 plane;
    bool active;
    bool parity;
};
```

`parity` is always false in the first implementation. The field reserves the
layout needed for future RAID parity.

### 7.3 Data Superblock

```c
struct ftl_data_superblock {
    u64 id;
    enum ftl_dsb_state state;
    struct ftl_dsb_member members[FTL_DSB_MAX_MEMBERS];
    u32 member_count;
    u32 data_member_count;
    u32 parity_member_count;
    u32 write_row;
    u32 write_member;
    u32 pages_per_member;
    _Atomic u64 valid_pages;
    _Atomic u64 invalid_pages;
    u64 erase_count_min;
    u64 erase_count_max;
    u64 last_write_ts;
    struct ftl_data_superblock *next;
    struct ftl_data_superblock *prev;
};
```

### 7.4 Data Superblock Manager

```c
struct ftl_dsb_mgr {
    struct ftl_data_superblock *groups;
    u64 group_count;
    u64 next_group_id;

    struct ftl_data_superblock *free_list;
    struct ftl_data_superblock *open_list;
    struct ftl_data_superblock *closed_list;
    struct ftl_data_superblock *gc_list;

    u32 target_width;
    u32 min_width;
    u32 parity_width;
    bool enabled;
    struct ftl_backend_sched *backend_sched;

    struct mutex lock;
};
```

Initial defaults:

```text
enabled      = true
target_width = min(64, channel_count * chips_per_channel * dies_per_chip * planes_per_die)
min_width    = min(8, target_width)
parity_width = 0
```

If the device has fewer than eight lanes, `min_width` becomes `target_width`.

## 8. Lane Selection and Allocation

The data superblock manager builds one group by selecting up to `target_width`
physical blocks, preferring one member per lane.

Lane enumeration:

```text
lane_id =
  (((channel * chips_per_channel + chip) * dies_per_chip + die)
    * planes_per_die + plane)
```

Allocation rules:

1. Skip `BAD` and `RESERVED` blocks.
2. Prefer an available block from the exact lane.
3. If a lane is exhausted, skip it for this group.
4. A group is valid only when `member_count >= min_width`.
5. Member blocks transition to `OPEN` while the group is open.
6. A physical block belongs to at most one data superblock at a time.

The existing `(channel, plane)` free shards remain the physical free pool in
the first implementation. The DSB allocator calls a new helper that allocates
by full lane:

```c
struct block_desc *block_alloc_for_lane(struct block_mgr *mgr,
                                        u32 channel,
                                        u32 chip,
                                        u32 die,
                                        u32 plane);
```

The first implementation of this helper scans the existing `(channel, plane)`
shard and picks a matching `chip/die` block under that shard lock. Dedicated
full-lane free shards are a separate allocator optimization and are not required
for the first DSB feature.

## 9. Host Write Path

Current write placement writes one page to one CWB block. New placement writes
across an open data superblock:

```text
select open data superblock
member = write_member
row    = write_row
PPN    = member.block physical coordinates + row
program page
update L2P / TAA
advance write_member
if write_member == data_member_count:
    write_member = 0
    write_row++
if write_row == pages_per_member:
    close data superblock
```

Sequential LBAs will naturally stripe across members:

```text
LBA 0 -> member 0 row 0
LBA 1 -> member 1 row 0
...
LBA N -> member N row 0
LBA N+1 -> member 0 row 1
```

The read path remains page-addressed because L2P stores exact PPN.

The first implementation keeps one host-write open DSB and one GC-destination
open DSB per FTL context. A separate optimization phase can add multiple open
DSBs keyed by namespace or workload class.

Program operations are submitted to the backend scheduler using
`FTL_BACKEND_HOST_WRITE` priority for foreground writes and
`FTL_BACKEND_GC_RELOCATE_WRITE` priority for GC destination writes. Sequential
high-QD writes across a DSB stripe row should therefore produce concurrent
programs across multiple channel workers when the group spans multiple channels.
The DSB cursor controls physical placement; the backend scheduler controls issue
order, media latency, and completion.

For a 16-channel device, a DSB with at least one member per channel can have one
program from the current stripe row active on each channel at the same simulated
time, subject to per-die and global inflight limits. If the DSB contains more
members than channels, the extra members are admitted in channel-local waves
rather than as unbounded parallel work.

## 10. Invalid Page Accounting

Invalidation must update both physical block and DSB counters.

Sources of invalidation:

1. overwrite of an existing LBA
2. TRIM / DSM deallocate
3. Format NVM
4. Sanitize block erase / crypto erase
5. GC relocation failure that removes a stale mapping

Required lookup:

```text
old PPN -> block_desc -> dsb_id/member -> data superblock
```

The design adds lightweight reverse ownership metadata:

```c
struct block_desc {
    ...
    u64 dsb_id;
    u32 dsb_member;
};
```

`dsb_id == 0` means no owning data superblock. Group IDs start at 1.

When a mapped page is invalidated:

```text
physical block valid_page_count--
physical block invalid_page_count++
data superblock valid_pages--
data superblock invalid_pages++
```

Counter updates should use atomics, matching existing block counter style.

## 11. GC Design

### 11.1 Victim Selection

GC should select a closed data superblock, not a single physical block.

Initial greedy score:

```text
invalid_ratio = invalid_pages / max(1, valid_pages + invalid_pages)
score = invalid_ratio, tie-breaker invalid_pages
```

Cost-benefit score:

```text
score = (valid_pages + 1) * (erase_count_avg + 1)
lower score is better
```

FIFO score:

```text
oldest last_write_ts
```

### 11.2 Relocation

GC relocation scans L2P/TAA to find PPNs that point into any member block of the
victim data superblock.

For each live page:

```text
read source page + spare/OOB
allocate/write destination page in GC destination data superblock
update mapping
preserve T10 PI metadata by passing spare buffer through
```

The MT path must use conditional update:

```text
taa_update_if_equal(lba, old_src_ppn, new_dst_ppn)
```

If a host write races with GC relocation, host write wins. The GC-written
destination page becomes unreachable and is reclaimed by a subsequent GC pass.

Relocation uses a bounded pipeline:

```text
while victim has live pages and relocation tokens are available:
    submit FTL_BACKEND_GC_RELOCATE_READ for source PPN
    on read completion:
        allocate destination PPN from gc_open_dsb
        submit FTL_BACKEND_GC_RELOCATE_WRITE for destination PPN
    on program completion:
        taa_update_if_equal(lba, old_src_ppn, new_dst_ppn)
```

Relocation concurrency is limited by `max_gc_ops_inflight`, per-channel worker
admission, and per-die exclusivity. Host reads and host writes always keep
priority over queued relocation work. This lets GC exploit multiple channels
without turning relocation into a foreground latency cliff.

### 11.3 Erase and Reclaim

After live pages are moved:

```text
DSB_GC -> DSB_ERASING
submit erase for each active member block
wait for all admitted erase completions
for each member completion:
    if erase succeeds:
        block_free()
    else:
        block_mark_bad()
```

The data superblock returns to `FREE` only if enough members were successfully
reclaimed to remain useful in future allocation. Otherwise it transitions to
`RETIRED`.

DSB erase is a group-level reclaim transaction, but member block erases are
issued through the backend scheduler. The scheduler may run member erases in
parallel when the members sit on different channels and dies.

Erase admission rules:

1. Submit one erase request per active member block.
2. Route each request to the worker for `member.channel`.
3. Admit at most `max_gc_erase_inflight` erase requests globally.
4. Admit at most `max_erase_per_channel` erase requests per channel.
5. Admit at most one erase against the same die when `max_ops_per_die == 1`.
6. Keep host I/O priority above queued erase requests.
7. Treat erase completion as asynchronous; DSB state remains `ERASING` until all
   member completions have been collected.

Default behavior on a 16-channel SSD model:

```text
16-channel DSB, 16 members, one member per channel:
    up to 16 member erases can be active concurrently

16-channel DSB, 64 members, four members per channel:
    erase completes in channel-local waves
    default upper bound is 16 active erases, one per channel
```

The implementation must not perform a CPU-side serial erase loop that blocks on
each member before issuing the next member. A serial loop would preserve logical
correctness but would fail the simulator goal of modeling controller-level
channel parallelism.

### 11.4 Partial Abort

If GC aborts because of transient busy, admission control, or no destination
space:

```text
DSB_GC -> DSB_CLOSED
already relocated mappings remain valid
victim can be selected again by a subsequent GC pass
```

This abort path applies before `FTL_DSB_ERASING` starts. After the first member
erase is admitted, the victim is already unmapped and must complete reclaim as
`FREE` or `RETIRED`; failed member erases are handled by marking individual
blocks bad.

## 12. TRIM / DSM / Deallocate Design

TRIM semantics stay compatible with current behavior.

### 12.1 Commands Covered

NVMe and host-facing commands that map to deallocation:

1. NVMe Dataset Management with AD bit set
2. NBD `NBD_CMD_TRIM`
3. virtio-blk discard
4. Format NVM
5. Sanitize block erase
6. Sanitize crypto erase

Related but not deallocation:

1. Write Zeroes writes zero-filled data and allocates physical pages.
2. Sanitize overwrite writes zero-filled data across the namespace.

### 12.2 DSM Range Handling

DSM deallocate remains range-based:

```text
for each range:
    for each LBA in range:
        remove L2P/TAA mapping
        mark old PPN invalid in physical block
        mark old PPN invalid in owning data superblock
```

`nlb == 0` ranges remain no-ops. Invalid namespace or malformed range buffers
continue to return invalid-field behavior through the existing dispatcher.

### 12.3 Host-Visible Read After TRIM

Internal direct read:

```text
unmapped LBA -> HFSSS_ERR_NOENT
```

NBD/QEMU read path:

```text
unmapped LBA -> zero-filled successful read
```

This matches current `dlfeat=1` expectations and existing blackbox tests.

### 12.4 TRIM Journal and Checkpoint

The current journal stores one `JRNL_OP_TRIM` per LBA. With large ranges this is
correct but inefficient.

Add a range journal operation:

```c
enum journal_op {
    JRNL_OP_WRITE = 1,
    JRNL_OP_TRIM = 2,
    JRNL_OP_TRIM_RANGE = 3,
};

struct journal_entry_v2 {
    u32 op;
    u32 flags;
    u64 lba;
    u64 ppn_raw;
    u64 sequence;
    u64 length;       /* valid for TRIM_RANGE, in LBAs */
    u64 dsb_id;       /* owner hint, 0 when the journal writer did not record it */
};
```

Replay rules:

- `JRNL_OP_WRITE`: install LBA -> PPN
- `JRNL_OP_TRIM`: remove one LBA
- `JRNL_OP_TRIM_RANGE`: remove `[lba, lba + length)`

Checkpoint rules:

- The L2P checkpoint stores only live mappings.
- Trimmed LBAs are represented by absence from the checkpoint.
- DSB counters are rebuilt from live mappings and optional DSB checkpoint data.

## 13. L2P and DSB Checkpoint Design

The current checkpoint stores live LBA -> PPN pairs. Keep that as the
authoritative mapping checkpoint.

Add checkpoint format versioning and DSB metadata pages.

### 13.1 Page Types

Extend page types:

```c
enum sb_page_type {
    SB_PAGE_HEADER = 0,
    SB_PAGE_CKPT_DATA = 1,
    SB_PAGE_JRNL_DATA = 2,
    SB_PAGE_CKPT_END = 3,
    SB_PAGE_DSB_DATA = 4,
    SB_PAGE_DSB_END = 5,
};
```

### 13.2 Checkpoint Header Flags

Use the existing header fields and add version flags in the payload of the
header page rather than changing `struct sb_page_header` size.

Header payload:

```c
struct sb_checkpoint_manifest {
    u32 format_version;      /* 1 = current, 2 = DSB-aware */
    u32 flags;
    u64 ckpt_sequence;
    u64 l2p_entry_count;
    u64 dsb_record_count;
    u64 journal_entry_count;
};
```

`format_version == 1` means existing checkpoints. `format_version == 2` means
the checkpoint contains DSB pages after L2P pages when `dsb_record_count > 0`.

### 13.3 L2P Checkpoint Entry

Keep the existing entry stable:

```c
struct ckpt_entry {
    u64 lba;
    u64 ppn_raw;
};
```

This avoids changing read path and existing recovery logic.

### 13.4 DSB Checkpoint Record

```c
struct dsb_ckpt_record {
    u64 dsb_id;
    u32 state;
    u32 member_count;
    u32 data_member_count;
    u32 parity_member_count;
    u32 write_row;
    u32 write_member;
    u32 pages_per_member;
    u64 valid_pages;
    u64 invalid_pages;
    u64 erase_count_min;
    u64 erase_count_max;
    u64 last_write_ts;
};
```

Member records:

```c
struct dsb_member_ckpt_record {
    u64 dsb_id;
    u32 member_index;
    u32 lane_id;
    u32 channel;
    u32 chip;
    u32 die;
    u32 plane;
    u32 block_id;
    u32 flags;      /* active/parity/bad-at-checkpoint */
};
```

The checkpoint writer emits one `dsb_ckpt_record` followed by
`member_count` member records.

### 13.5 Recovery

Recovery order:

```text
1. Read newest checkpoint manifest.
2. Load L2P checkpoint entries.
3. Load DSB records if format_version >= 2.
4. Replay journal entries after the checkpoint.
5. Rebuild P2L from L2P.
6. Rebuild physical block valid/invalid counters from L2P.
7. Rebuild DSB counters from L2P and loaded DSB ownership.
8. Rebuild free/open/closed/GC lists.
```

If DSB records are missing or invalid but L2P is valid:

```text
recover by grouping blocks from live PPNs into conservative CLOSED DSBs
open write cursors are not trusted
new writes allocate fresh DSBs
```

If L2P checkpoint fails CRC:

```text
return HFSSS_ERR_IO, matching current no-fallback checkpoint behavior
```

## 14. RAID Parity Future Design

Parity is not implemented in the first data superblock feature. The first
feature must reserve layout and metadata so parity can be added without another
checkpoint redesign.

### 14.1 Parity Mode

Add config:

```c
enum ftl_dsb_parity_mode {
    FTL_DSB_PARITY_NONE = 0,
    FTL_DSB_PARITY_RAID5 = 1,
    FTL_DSB_PARITY_RAID6 = 2,
};
```

Initial default:

```text
FTL_DSB_PARITY_NONE
```

### 14.2 RAID5 Layout

For each stripe row:

```text
data members:  member_count - 1
parity member: row % member_count
```

Parity is XOR of data pages in that row.

PPN mapping still points each LBA to its data page. Parity pages are not mapped
by L2P; they are tracked by DSB metadata.

### 14.3 RAID6 Layout

Reserved design:

```text
data members: member_count - 2
P parity: XOR
Q parity: Reed-Solomon over GF(2^8)
```

RAID6 is deferred because it requires a tested GF implementation and recovery
matrix logic.

### 14.4 Degraded Member Handling

The parity implementation supports these failure classes:

1. member block program failure
2. member block erase failure
3. read failure during host read
4. read failure during GC relocation

RAID5 behavior:

```text
single failed member -> reconstruct from remaining data + parity
two failed members   -> unrecoverable, return media error
```

RAID6 behavior:

```text
up to two failed members -> reconstruct
more than two            -> unrecoverable
```

### 14.5 Parity Checkpoint

The DSB checkpoint record already stores:

```text
parity_member_count
member flags
state
```

Add parity-specific extension records only when parity is enabled:

```c
struct dsb_parity_ckpt_record {
    u64 dsb_id;
    u32 parity_mode;
    u32 rotation_seed;
    u64 parity_rows_committed;
    u64 degraded_member_mask_low;
    u64 degraded_member_mask_high;
};
```

The two masks support up to 128 members, even though the first DSB cap is 64.

## 15. Public API and Compatibility

No public NVMe or NBD command syntax changes are required for the first
implementation.

Internal API additions:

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
int dsb_reclaim_async(struct ftl_dsb_mgr *mgr,
                      struct ftl_data_superblock *dsb);
```

Backend scheduler API:

```c
int backend_sched_init(struct ftl_backend_sched *sched,
                       const struct ftl_config *cfg);
void backend_sched_cleanup(struct ftl_backend_sched *sched);
int backend_sched_submit(struct ftl_backend_sched *sched,
                         struct ftl_backend_op *op);
void backend_sched_wait_group(struct ftl_backend_group *group);
```

`backend_sched_submit()` is non-blocking after queue admission. Completion is
reported through `op->complete`. `backend_sched_wait_group()` is used only by
operations that need a group barrier, such as DSB erase reclaim or a test that
must wait for deterministic completion.

FTL context addition:

```c
struct ftl_ctx {
    ...
    struct ftl_backend_sched backend_sched;
    struct ftl_dsb_mgr dsb_mgr;
    struct ftl_data_superblock *host_open_dsb;
    struct ftl_data_superblock *gc_open_dsb;
};
```

The first implementation keeps `struct cwb` only where existing tests or
headers still require it. New placement code uses DSB cursors.

## 16. Migration Plan

### Phase 1: Metadata-only DSB Manager

Add DSB structs, initialization, allocation, state transitions, and tests.
Do not change host write placement yet.

### Phase 2: Backend Channel Scheduler

Add the backend scheduler, one channel worker per configured channel, priority
queues, per-die exclusivity, and inflight counters. Route test-only synthetic
read/program/erase requests through it before changing the FTL data path.

### Phase 3: Host Write Placement

Route `ftl_write_page()` and `ftl_write_page_mt_ex()` through open DSB cursors.
Read mapping remains page-addressed through L2P, while backend read issue routes
through the channel scheduler.

### Phase 4: DSB-aware Invalidation and TRIM

Update overwrite and TRIM paths to update DSB counters.

### Phase 5: DSB-aware GC

Move victim selection and relocation from single block to data superblock. Route
relocation reads, relocation programs, and member block erases through the
backend scheduler.

### Phase 6: DSB Checkpoint

Add checkpoint format version 2, DSB records, range trim journal entries, and
recovery rebuild.

### Phase 7: RAID Parity

Add RAID5 parity generation, parity page placement, degraded read recovery, GC
parity relocation, and parity checkpoint records.

RAID6 is a separate feature after RAID5 is stable.

## 17. Testing Strategy

### Unit Tests

1. DSB manager creates groups with distinct lanes.
2. DSB allocation never includes `BAD` or `RESERVED` blocks.
3. DSB open/close/GC/free transitions update lists and counters.
4. Sequential writes stripe across members before advancing row.
5. Overwrite invalidates both block and DSB counters.
6. TRIM range invalidates both block and DSB counters.
7. DSB victim selection picks the highest invalid ratio group.
8. DSB checkpoint round-trips group metadata and members.
9. Recovery rebuilds DSB counters from L2P.
10. Large TRIM range journal replay clears all expected mappings.
11. Backend scheduler creates one worker per configured channel.
12. Scheduler allows operations on different channels to complete in the same
    simulated latency window.
13. Scheduler serializes conflicting operations on the same die when
    `max_ops_per_die == 1`.
14. DSB erase admission respects global, per-channel, and per-die limits.

### Integration Tests

1. Existing `test_ftl`, `test_gc_mt`, `test_mt_ftl`, and `test_dsm` continue to pass.
2. Multi-threaded random write/read workload preserves data.
3. GC after DSB relocation preserves all live pages.
4. TRIM after DSB placement returns `NOENT` internally and zeroes through NBD.
5. Format NVM and sanitize deallocate all mappings and reset DSB counters.
6. Recovery after writes, trims, and GC produces the same L2P-visible state.
7. A 16-channel configuration can have host reads or programs active on all 16
   channel workers.
8. A 16-member DSB erase issues member erases across 16 channels concurrently
   when each member sits on a different channel.
9. A 64-member DSB erase completes in waves when limited to one erase per
   channel, without blocking host reads behind queued GC erase work.

### Performance Tests

Compare before and after:

1. sequential write throughput
2. random write throughput
3. mixed read/write/trim workload
4. GC p99 latency under low free-block pressure
5. backend die utilization distribution
6. channel worker utilization distribution
7. maximum observed host I/O latency while GC erase is active
8. DSB erase wall-clock simulation time versus member count and channel count

Expected first-order result: sequential and high-QD write workloads distribute
programs across more backend lanes than the current `(channel, plane)` CWB model.
For a 16-channel configuration, high-QD sequential writes should show work on
all 16 channel workers when DSB membership includes one active member per
channel.

## 18. Risks and Mitigations

### Risk: Confusing Metadata Superblock and Data Superblock

Mitigation:

- Keep files and APIs distinct.
- Existing metadata code remains `superblock.*`.
- New data placement code uses `data_superblock.*` or `dsb_*`.

### Risk: Large GC Rewrite

Mitigation:

- First preserve page-level PPN and HAL APIs.
- Convert victim selection before adding parity or HAL batch commands.
- Keep old block-level GC tests and add DSB-level equivalents.

### Risk: Checkpoint Format Regression

Mitigation:

- Keep `ckpt_entry` stable.
- Use manifest-based versioning.
- Continue accepting version 1 checkpoints.
- Treat DSB checkpoint as reconstructable from L2P when needed.

### Risk: Uneven Lane Exhaustion

Mitigation:

- Allow partial-width groups above `min_width`.
- Track actual `member_count` per group.
- Add tests for missing bad/reserved/exhausted lanes.

### Risk: Scheduler Nondeterminism

Mitigation:

- Keep scheduler tests on a deterministic simulated clock.
- Record operation sequence IDs for tie-breaking inside each channel queue.
- Keep host I/O priority rules explicit and covered by starvation tests.
- Expose scheduler counters for active reads, programs, erases, and queued GC
  work.

### Risk: GC Erase Starves Foreground I/O

Mitigation:

- Enforce `max_gc_ops_inflight` and `max_gc_erase_inflight`.
- Limit default erase admission to one active erase per channel.
- Keep host read and host write queues above GC queues.
- Add integration tests that submit host reads while a DSB erase is in progress.

### Risk: Parity Scope Expansion

Mitigation:

- Reserve parity fields now.
- Do not implement parity in the first DSB feature.
- Require a dedicated RAID5 plan before parity code lands.

## 19. Acceptance Criteria

The data superblock feature is complete when:

1. New DSB manager unit tests pass.
2. Host write placement stripes across DSB members.
3. GC selects and reclaims DSB groups.
4. Overwrite and TRIM update DSB accounting.
5. Checkpoint version 2 can persist and recover DSB metadata.
6. Existing direct API and NBD read-after-trim behavior remains unchanged.
7. Full firmware tests and blackbox trim verification pass.
8. A 16-channel configuration runs 16 channel workers and can execute backend
   operations on all 16 channels concurrently.
9. DSB erase is implemented as asynchronous per-member erase requests with
   global, per-channel, and per-die admission limits.
10. GC relocation uses bounded scheduler tokens and does not starve host I/O.

RAID parity is complete only in its separate feature when:

1. RAID5 parity pages are generated and persisted.
2. Single-member read failure can be reconstructed.
3. GC preserves parity state.
4. Parity checkpoint records recover degraded state correctly.
