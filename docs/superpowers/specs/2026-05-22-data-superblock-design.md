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

## 7. Data Structures

### 7.1 Data Superblock State

```c
enum ftl_dsb_state {
    FTL_DSB_FREE = 0,
    FTL_DSB_OPEN = 1,
    FTL_DSB_CLOSED = 2,
    FTL_DSB_GC = 3,
    FTL_DSB_RETIRED = 4,
};
```

State transitions:

```text
FREE -> OPEN -> CLOSED -> GC -> FREE
                         \     \
                          \     -> RETIRED
                           -> RETIRED

GC -> CLOSED   when relocation aborts without data loss
```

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

### 11.3 Erase and Reclaim

After live pages are moved:

```text
for each active member block:
    erase physical block
    if erase succeeds:
        block_free()
    else:
        block_mark_bad()
```

The data superblock returns to `FREE` only if enough members were successfully
reclaimed to remain useful in future allocation. Otherwise it transitions to
`RETIRED`.

### 11.4 Partial Abort

If GC aborts because of transient busy, admission control, or no destination
space:

```text
DSB_GC -> DSB_CLOSED
already relocated mappings remain valid
victim can be selected again by a subsequent GC pass
```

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
```

FTL context addition:

```c
struct ftl_ctx {
    ...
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

### Phase 2: Host Write Placement

Route `ftl_write_page()` and `ftl_write_page_mt_ex()` through open DSB cursors.
Reads remain unchanged.

### Phase 3: DSB-aware Invalidation and TRIM

Update overwrite and TRIM paths to update DSB counters.

### Phase 4: DSB-aware GC

Move victim selection and relocation from single block to data superblock.

### Phase 5: DSB Checkpoint

Add checkpoint format version 2, DSB records, range trim journal entries, and
recovery rebuild.

### Phase 6: RAID Parity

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

### Integration Tests

1. Existing `test_ftl`, `test_gc_mt`, `test_mt_ftl`, and `test_dsm` continue to pass.
2. Multi-threaded random write/read workload preserves data.
3. GC after DSB relocation preserves all live pages.
4. TRIM after DSB placement returns `NOENT` internally and zeroes through NBD.
5. Format NVM and sanitize deallocate all mappings and reset DSB counters.
6. Recovery after writes, trims, and GC produces the same L2P-visible state.

### Performance Tests

Compare before and after:

1. sequential write throughput
2. random write throughput
3. mixed read/write/trim workload
4. GC p99 latency under low free-block pressure
5. backend die utilization distribution

Expected first-order result: sequential and high-QD write workloads distribute
programs across more backend lanes than the current `(channel, plane)` CWB model.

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

RAID parity is complete only in its separate feature when:

1. RAID5 parity pages are generated and persisted.
2. Single-member read failure can be reconstructed.
3. GC preserves parity state.
4. Parity checkpoint records recover degraded state correctly.
