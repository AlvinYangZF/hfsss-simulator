# FTL Dump and Rebuild Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build an independent FTL dump/rebuild mechanism for L2P tables, multi-level mapping pages, mutation logs/journals, and TRIM bitmaps so engineers can debug, validate, and offline-rebuild mapping state without making P2L a persistent source of truth.

**Architecture:** Add a standalone FTL dump module that exports versioned binary sections plus a human-readable summary. Dump inputs are runtime mapping state, ordered mutation records, persistent journal records, and TRIM bitmap/range state. Rebuild loads a base L2P/multi-level map snapshot, replays ordered write/GC/TRIM records, reapplies trim state by sequence rules, then rebuilds P2L as a derived runtime index.

**Tech Stack:** C11, existing FTL mapping/superblock/journal types, CRC32 helper, pthread locks for snapshot readers, unit tests in the existing Makefile harness. Optional CLI tooling is limited to local debug use and is not part of the boot path.

**Reference:** This plan is intentionally separate from `docs/superpowers/plans/2026-05-23-single-ftl-read-write-split-dsb.md`.

**Ordering with Single-FTL Split Plan:** If this dump plan is implemented after `2026-05-23-single-ftl-read-write-split-dsb.md`, per-stream open DSB pointers are runtime placement hints, not authoritative rebuild metadata. Version 1 live dumps exclude those open DSB pointers unless a future `FTL_DUMP_INCLUDE_RUNTIME_DEBUG` flag is added. Rebuild derives P2L and live counts from L2P, ordered map/journal records, and TRIM state; it must not require open DSB pointers.

**Scope Boundaries:**
- This plan does not modify normal power-on recovery, checkpoint selection, or power-loss paths.
- This plan does not make P2L persistent authoritative metadata.
- This plan does not change DSB internal placement, bad-block replacement, or retire policy.
- This plan does not add visualization dashboards. It only emits dump files, summary files, and structured rebuild reports for future visualization work.

---

## Design Position

### Why P2L Is Not Persisted

P2L is useful for GC acceleration and debug checks, but L2P remains the authoritative mapping:

```text
authoritative: L2P + ordered mutation records + TRIM state
derived:       P2L, block live counts, DSB live counts
```

Persisting P2L as a recovery source creates a double-authority problem:

```text
L2P says LBA X -> PPN A
P2L says PPN B -> LBA X
journal says X was trimmed after B
```

The rebuild path avoids that by reconstructing P2L from rebuilt L2P and by reporting P2L dump mismatches as diagnostics only.

### What This Dump/Rebuild Mechanism Is For

Use cases:

1. Offline diagnosis after long-tail latency, GC anomalies, or mapping inconsistency.
2. Deterministic reproduction of mapping state from a running simulator.
3. Validation that runtime L2P, mapping logs, TRIM bitmap, and P2L-derived indexes agree.
4. Emergency forensic rebuild experiments without changing normal boot recovery.

Non-use cases:

1. Normal power-on recovery.
2. UPLP emergency metadata flush.
3. Replacing `sb_checkpoint_*` or `sb_recover_*`.
4. Making P2L or debug dumps part of the persisted SSD metadata contract.

---

## Dump Format

Create a versioned binary dump file with sections:

```text
FTLD header
manifest section
L2P flat section
multi-level map directory section
multi-level map page section(s)
map mutation log section
persistent journal mirror section
TRIM bitmap section
TRIM range log section
optional P2L debug section
summary section
```

Every section has:

```c
struct ftl_dump_section_header {
    u32 type;
    u32 version;
    u64 offset;
    u64 length;
    u64 record_count;
    u64 base_sequence;
    u64 end_sequence;
    u32 crc32;
    u32 flags;
};
```

The file starts with:

```c
#define FTL_DUMP_MAGIC 0x44505446u /* little-endian bytes: "FTPD" */
#define FTL_DUMP_VERSION 1u

struct ftl_dump_file_header {
    u32 magic;
    u32 version;
    u32 header_size;
    u32 section_count;
    u64 created_ns;
    u64 total_lbas;
    u64 page_size;
    u64 snapshot_sequence;
    u32 flags;
    u32 header_crc32;
};
```

### CRC Scope

All dump integers are serialized little-endian. CRC fields are computed after all non-CRC fields are populated.

- `ftl_dump_file_header.header_crc32` covers exactly `header_size` bytes of the file header with `header_crc32` set to zero for the calculation.
- `ftl_dump_section_header.crc32` covers the section payload bytes only, not the section header.
- A reader validates the file header first, then each section header's bounds, then the payload CRC.

Section types:

```c
enum ftl_dump_section_type {
    FTL_DUMP_SECTION_MANIFEST = 1,
    FTL_DUMP_SECTION_L2P_FLAT = 2,
    FTL_DUMP_SECTION_MAP_DIRECTORY = 3,
    FTL_DUMP_SECTION_MAP_PAGE = 4,
    FTL_DUMP_SECTION_MAP_LOG = 5,
    FTL_DUMP_SECTION_SB_JOURNAL = 6,
    FTL_DUMP_SECTION_TRIM_BITMAP = 7,
    FTL_DUMP_SECTION_TRIM_RANGE_LOG = 8,
    FTL_DUMP_SECTION_P2L_DEBUG = 9,
    FTL_DUMP_SECTION_SUMMARY = 10,
};
```

The dump writer may omit sections that do not exist in the current branch. For example, before the new runtime `ftl_map_ctx` lands, `MAP_DIRECTORY` and `MAP_PAGE` can be absent while `L2P_FLAT` exists.

---

## Rebuild Semantics

Rebuild order:

```text
1. Validate header and section CRCs.
2. Load base L2P state from L2P_FLAT or MAP_DIRECTORY + MAP_PAGE sections.
3. Apply ordered map mutation log records newer than base_sequence.
4. Apply persistent journal mirror records newer than base_sequence if present.
5. Apply TRIM bitmap when its epoch equals the base snapshot epoch.
6. Apply TRIM range log records newer than base_sequence.
7. Rebuild P2L from the final L2P image.
8. Compare optional P2L debug dump against rebuilt P2L and report mismatches.
9. Emit a rebuild report with counts, skipped records, conflicts, and CRC status.
```

Important sequence rule:

```text
TRIM bitmap is a snapshot of unmapped state at bitmap_epoch.
TRIM range log is ordered mutation history after bitmap_epoch.
If a WRITE record has a higher sequence than a TRIM bit/range, WRITE wins.
If a TRIM record has a higher sequence than a WRITE record, TRIM wins.
```

A pure trim bitmap is not enough to resolve write-after-trim ordering. Therefore every bitmap dump includes:

```c
struct ftl_trim_bitmap_header {
    u64 base_lba;
    u64 lba_count;
    u64 bitmap_epoch;
    u64 bit_count;
    u32 word_bits;
    u32 flags;
};
```

and ordered trim range records are emitted when they exist.

---

## File Structure

Create:

- `include/ftl/ftl_dump.h`: public dump/rebuild API, file format structs, flags.
- `src/ftl/ftl_dump.c`: section writer/reader, CRC validation, rebuild engine.
- `tests/test_ftl_dump_format.c`: binary format, CRC, section parsing tests.
- `tests/test_ftl_dump_rebuild.c`: rebuild semantics tests over synthetic mapping data.
- `tests/test_ftl_dump_trim.c`: TRIM bitmap/range ordering tests.
- `tools/ftl_dump_tool.c`: optional local CLI for dump summary and offline rebuild verification.

Modify:

- `Makefile`: add `libhfsss-ftl` source, new tests, and optional tool target.
- `include/ftl/ftl.h`: include dump API only if direct snapshot from live `ftl_ctx` is wired.
- `src/ftl/ftl.c`: add non-invasive snapshot hooks after the core API exists.
- `src/ftl/superblock.c`: only add read-only journal export helper if existing journal data cannot be copied without exposing internals.

Do not modify:

- Normal calls to `sb_checkpoint_write_ex()`, `sb_checkpoint_read_ex()`, or `sb_recover_ex()`.
- DSB internals.
- Power-loss or clean power-cycle tests except to assert they remain unchanged.

---

## Phase 1: Dump File Format and Section IO

### Task 1: Add dump format tests

**Files:**
- Create: `tests/test_ftl_dump_format.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing header validation test**

Create `tests/test_ftl_dump_format.c`:

```c
#include "ftl/ftl_dump.h"
#include "common/common.h"
#include <assert.h>
#include <string.h>

static void test_header_init_sets_magic_and_version(void)
{
    struct ftl_dump_file_header hdr;
    memset(&hdr, 0, sizeof(hdr));

    assert(ftl_dump_header_init(&hdr, 1024, 4096, 123) == HFSSS_OK);
    assert(hdr.magic == FTL_DUMP_MAGIC);
    assert(hdr.version == FTL_DUMP_VERSION);
    assert(hdr.total_lbas == 1024);
    assert(hdr.page_size == 4096);
    assert(hdr.snapshot_sequence == 123);
}

int main(void)
{
    test_header_init_sets_magic_and_version();
    return 0;
}
```

- [ ] **Step 2: Run test to verify failure**

Run:

```bash
make build/bin/test_ftl_dump_format
```

Expected: compile fails because `ftl/ftl_dump.h` does not exist.

### Task 2: Implement public dump format header

**Files:**
- Create: `include/ftl/ftl_dump.h`
- Create: `src/ftl/ftl_dump.c`
- Modify: `Makefile`

- [ ] **Step 1: Add header with stable structs**

Implement the structs from the Dump Format section plus:

```c
int ftl_dump_header_init(struct ftl_dump_file_header *hdr,
                         u64 total_lbas, u64 page_size,
                         u64 snapshot_sequence);

int ftl_dump_section_crc(const void *data, u64 len, u32 *crc_out);
```

- [ ] **Step 2: Add minimal implementation**

In `src/ftl/ftl_dump.c`:

```c
#include "ftl/ftl_dump.h"
#include "common/crc32.h"
#include <string.h>

int ftl_dump_header_init(struct ftl_dump_file_header *hdr,
                         u64 total_lbas, u64 page_size,
                         u64 snapshot_sequence)
{
    if (!hdr || total_lbas == 0 || page_size == 0) {
        return HFSSS_ERR_INVAL;
    }
    memset(hdr, 0, sizeof(*hdr));
    hdr->magic = FTL_DUMP_MAGIC;
    hdr->version = FTL_DUMP_VERSION;
    hdr->header_size = sizeof(*hdr);
    hdr->total_lbas = total_lbas;
    hdr->page_size = page_size;
    hdr->snapshot_sequence = snapshot_sequence;
    return HFSSS_OK;
}
```

If the project CRC helper is exposed as `hfsss_crc32`, include the correct header and implement:

```c
int ftl_dump_section_crc(const void *data, u64 len, u32 *crc_out)
{
    if (!data || !crc_out) {
        return HFSSS_ERR_INVAL;
    }
    *crc_out = hfsss_crc32(data, len);
    return HFSSS_OK;
}
```

- [ ] **Step 3: Run format test**

Run:

```bash
build/bin/test_ftl_dump_format
```

Expected: pass.

- [ ] **Step 4: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c tests/test_ftl_dump_format.c Makefile
git commit -m "feat(ftl): add dump file format primitives"
```

### Task 3: Add section writer/reader

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `src/ftl/ftl_dump.c`
- Modify: `tests/test_ftl_dump_format.c`

- [ ] **Step 1: Add failing section round-trip test**

Append:

```c
static void test_section_round_trip_validates_crc(void)
{
    struct ftl_dump_section_header sh;
    const char payload[] = "mapping-section";
    u8 out[256];
    u64 written = 0;

    assert(ftl_dump_write_section_to_mem(out, sizeof(out),
           FTL_DUMP_SECTION_SUMMARY, payload, sizeof(payload),
           10, 20, &sh, &written) == HFSSS_OK);
    assert(sh.type == FTL_DUMP_SECTION_SUMMARY);
    assert(sh.record_count == 1);
    assert(sh.base_sequence == 10);
    assert(sh.end_sequence == 20);
    assert(written == sizeof(sh) + sizeof(payload));
    assert(ftl_dump_validate_section(out, written, &sh) == HFSSS_OK);

    out[sizeof(sh)] ^= 0x1;
    assert(ftl_dump_validate_section(out, written, &sh) != HFSSS_OK);
}
```

- [ ] **Step 2: Implement memory writer/validator**

Add APIs:

```c
int ftl_dump_write_section_to_mem(u8 *dst, u64 dst_len,
                                  enum ftl_dump_section_type type,
                                  const void *payload, u64 payload_len,
                                  u64 base_sequence, u64 end_sequence,
                                  struct ftl_dump_section_header *out_hdr,
                                  u64 *written_out);

int ftl_dump_validate_section(const u8 *src, u64 src_len,
                              struct ftl_dump_section_header *hdr_out);
```

- [ ] **Step 3: Run tests**

Run:

```bash
build/bin/test_ftl_dump_format
```

Expected: pass.

- [ ] **Step 4: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c tests/test_ftl_dump_format.c
git commit -m "feat(ftl): add dump section round-trip validation"
```

---

## Phase 2: L2P and Multi-Level Mapping Dump

### Task 4: Add flat L2P dump tests

**Files:**
- Create: `tests/test_ftl_dump_rebuild.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing flat L2P dump test**

Create synthetic entries:

```c
static void test_flat_l2p_dump_round_trip(void)
{
    struct ftl_dump_l2p_record records[2];
    struct ftl_dump_rebuild_ctx rebuild;
    union ppn ppn;

    records[0].lba = 5;
    records[0].ppn_raw = 0x100;
    records[0].sequence = 10;
    records[1].lba = 7;
    records[1].ppn_raw = 0x200;
    records[1].sequence = 11;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_l2p_records(&rebuild, records, 2) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 5, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x100);
    assert(ftl_dump_rebuild_lookup(&rebuild, 7, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x200);
    ftl_dump_rebuild_cleanup(&rebuild);
}
```

- [ ] **Step 2: Run and verify failure**

Run:

```bash
make build/bin/test_ftl_dump_rebuild
```

Expected: missing rebuild symbols.

### Task 5: Implement flat L2P dump/rebuild records

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `src/ftl/ftl_dump.c`
- Modify: `tests/test_ftl_dump_rebuild.c`

- [ ] **Step 1: Add record type**

```c
struct ftl_dump_l2p_record {
    u64 lba;
    u64 ppn_raw;
    u64 sequence;
    u32 flags;
    u32 reserved;
};
```

- [ ] **Step 2: Add rebuild context**

```c
struct ftl_dump_rebuild_entry {
    u64 ppn_raw;
    u64 sequence;
    bool valid;
};

struct ftl_dump_rebuild_ctx {
    struct ftl_dump_rebuild_entry *l2p;
    u64 total_lbas;
    u64 applied_records;
    u64 skipped_records;
    bool initialized;
};
```

- [ ] **Step 3: Implement flat rebuild APIs**

```c
int ftl_dump_rebuild_init(struct ftl_dump_rebuild_ctx *ctx, u64 total_lbas);
void ftl_dump_rebuild_cleanup(struct ftl_dump_rebuild_ctx *ctx);
int ftl_dump_rebuild_apply_l2p_records(struct ftl_dump_rebuild_ctx *ctx,
                                       const struct ftl_dump_l2p_record *records,
                                       u64 count);
int ftl_dump_rebuild_lookup(struct ftl_dump_rebuild_ctx *ctx,
                            u64 lba, union ppn *ppn_out);
```

Rules:

```text
record with highest sequence wins for each LBA
invalid LBA >= total_lbas is skipped and counted
ppn_raw == 0 is treated as unmapped
```

- [ ] **Step 4: Run rebuild test**

Run:

```bash
build/bin/test_ftl_dump_rebuild
```

Expected: pass.

- [ ] **Step 5: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c tests/test_ftl_dump_rebuild.c Makefile
git commit -m "feat(ftl): add flat L2P dump rebuild records"
```

### Task 6: Add multi-level mapping page dump

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `src/ftl/ftl_dump.c`
- Modify: `tests/test_ftl_dump_rebuild.c`

- [ ] **Step 1: Add failing multi-level map page test**

The test creates one directory record and one page record:

```c
static void test_multilevel_map_page_rebuild(void)
{
    struct ftl_dump_map_dir_record dir;
    struct ftl_dump_map_page_record page;
    struct ftl_dump_rebuild_ctx rebuild;
    union ppn ppn;

    memset(&dir, 0, sizeof(dir));
    memset(&page, 0, sizeof(page));
    dir.map_page_id = 2;
    dir.base_lba = 1024;
    dir.entry_count = 512;
    dir.sequence = 50;

    page.map_page_id = 2;
    page.base_lba = 1024;
    page.entry_count = 512;
    page.entries[3].lba_delta = 3;
    page.entries[3].ppn_raw = 0x345;
    page.entries[3].sequence = 51;
    page.entries[3].state = FTL_DUMP_MAP_PRESENT;

    assert(ftl_dump_rebuild_init(&rebuild, 4096) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_map_pages(&rebuild, &dir, 1, &page, 1) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 1027, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x345);
    ftl_dump_rebuild_cleanup(&rebuild);
}
```

- [ ] **Step 2: Add multi-level structs**

```c
#define FTL_DUMP_MAP_PAGE_ENTRIES 512

enum ftl_dump_map_entry_state {
    FTL_DUMP_MAP_EMPTY = 0,
    FTL_DUMP_MAP_PRESENT = 1,
    FTL_DUMP_MAP_TRIMMED = 2,
};

struct ftl_dump_map_dir_record {
    u64 map_page_id;
    u64 base_lba;
    u32 entry_count;
    u64 sequence;
};

struct ftl_dump_map_page_entry {
    u16 lba_delta;
    u8 state;
    u8 reserved;
    u64 ppn_raw;
    u64 sequence;
};

struct ftl_dump_map_page_record {
    u64 map_page_id;
    u64 base_lba;
    u32 entry_count;
    struct ftl_dump_map_page_entry entries[FTL_DUMP_MAP_PAGE_ENTRIES];
};
```

Serialization rule:

```text
Version 1 writes the full fixed-size ftl_dump_map_page_record, including all 512 entries.
entry_count is the number of meaningful entries starting at entries[0].
entries at indexes entry_count..511 must be zero-filled and ignored by readers.
writers reject entry_count > FTL_DUMP_MAP_PAGE_ENTRIES; readers treat it as corrupt input.
```

- [ ] **Step 3: Implement page application**

Add:

```c
int ftl_dump_rebuild_apply_map_pages(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_map_dir_record *dirs,
    u64 dir_count,
    const struct ftl_dump_map_page_record *pages,
    u64 page_count);
```

Rules:

```text
directory record must match page.map_page_id
entry LBA is page.base_lba + entry.lba_delta
PRESENT installs mapping
TRIMMED clears mapping
EMPTY does nothing
highest sequence wins
```

- [ ] **Step 4: Run tests**

Run:

```bash
build/bin/test_ftl_dump_rebuild
```

Expected: pass.

- [ ] **Step 5: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c tests/test_ftl_dump_rebuild.c
git commit -m "feat(ftl): rebuild from multi-level mapping page dumps"
```

---

## Phase 3: Mutation Log and Journal Replay

### Task 7: Add map log rebuild semantics

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `src/ftl/ftl_dump.c`
- Modify: `tests/test_ftl_dump_rebuild.c`

- [ ] **Step 1: Add failing log ordering test**

```c
static void test_write_trim_log_sequence_ordering(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_map_log_record log[3];
    union ppn ppn;

    memset(log, 0, sizeof(log));
    log[0].op = FTL_DUMP_LOG_WRITE; log[0].lba = 9; log[0].new_ppn_raw = 0x900; log[0].sequence = 10;
    log[1].op = FTL_DUMP_LOG_TRIM;  log[1].lba = 9; log[1].sequence = 11;
    log[2].op = FTL_DUMP_LOG_WRITE; log[2].lba = 9; log[2].new_ppn_raw = 0x901; log[2].sequence = 12;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_map_log(&rebuild, log, 3) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 9, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x901);
    ftl_dump_rebuild_cleanup(&rebuild);
}
```

- [ ] **Step 2: Add log record type**

```c
enum ftl_dump_log_op {
    FTL_DUMP_LOG_WRITE = 1,
    FTL_DUMP_LOG_TRIM = 2,
    FTL_DUMP_LOG_GC_REMAP = 3,
    FTL_DUMP_LOG_GC_SKIP = 4,
};

struct ftl_dump_map_log_record {
    u64 sequence;
    enum ftl_dump_log_op op;
    u64 lba;
    u32 count;
    u64 old_ppn_raw;
    u64 new_ppn_raw;
    u32 stream_id;
    u64 dsb_id;
};
```

- [ ] **Step 3: Implement replay**

Add:

```c
int ftl_dump_rebuild_apply_map_log(struct ftl_dump_rebuild_ctx *ctx,
                                   const struct ftl_dump_map_log_record *records,
                                   u64 count);
```

Rules:

```text
WRITE installs new_ppn_raw for lba
TRIM clears [lba, lba + count)
GC_REMAP installs new_ppn_raw only if current mapping equals old_ppn_raw or current mapping is absent and force flag is set
GC_SKIP does not install mapping and increments skipped_records
record with sequence <= current entry sequence is ignored
```

- [ ] **Step 4: Run tests**

Run:

```bash
build/bin/test_ftl_dump_rebuild
```

Expected: pass.

- [ ] **Step 5: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c tests/test_ftl_dump_rebuild.c
git commit -m "feat(ftl): replay mapping mutation logs during dump rebuild"
```

### Task 8: Add persistent journal mirror replay

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `src/ftl/ftl_dump.c`
- Modify: `src/ftl/superblock.c` if a read-only export helper is required.
- Modify: `tests/test_ftl_dump_rebuild.c`

- [ ] **Step 1: Add failing journal mirror test**

Create records that mirror existing superblock journal semantics:

```c
static void test_sb_journal_mirror_replay(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_sb_journal_record jrnl[2];
    union ppn ppn;

    memset(jrnl, 0, sizeof(jrnl));
    jrnl[0].sequence = 20;
    jrnl[0].op = FTL_DUMP_JOURNAL_WRITE;
    jrnl[0].lba = 33;
    jrnl[0].ppn_raw = 0x3300;
    jrnl[0].length = 1;

    jrnl[1].sequence = 21;
    jrnl[1].op = FTL_DUMP_JOURNAL_TRIM_RANGE;
    jrnl[1].lba = 33;
    jrnl[1].length = 1;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_sb_journal(&rebuild, jrnl, 2) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 33, &ppn) == HFSSS_ERR_NOENT);
    ftl_dump_rebuild_cleanup(&rebuild);
}
```

- [ ] **Step 2: Add journal mirror record type**

```c
enum ftl_dump_journal_op {
    FTL_DUMP_JOURNAL_WRITE = 1,
    FTL_DUMP_JOURNAL_TRIM = 2,
    FTL_DUMP_JOURNAL_TRIM_RANGE = 3,
};

struct ftl_dump_sb_journal_record {
    u64 sequence;
    enum ftl_dump_journal_op op;
    u64 lba;
    u64 ppn_raw;
    u32 length;
    u32 flags;
};
```

- [ ] **Step 3: Implement journal replay**

Add:

```c
int ftl_dump_rebuild_apply_sb_journal(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_sb_journal_record *records,
    u64 count);
```

Map existing journal operations:

```text
JRNL_OP_WRITE      -> FTL_DUMP_JOURNAL_WRITE
JRNL_OP_TRIM       -> FTL_DUMP_JOURNAL_TRIM
JRNL_OP_TRIM_RANGE -> FTL_DUMP_JOURNAL_TRIM_RANGE
```

- [ ] **Step 4: Add read-only exporter only if needed**

If journal internals cannot be copied from `superblock_ctx`, add:

```c
int sb_journal_export_records(struct superblock_ctx *sb,
                              struct ftl_dump_sb_journal_record *out,
                              u64 max_records,
                              u64 *count_out);
```

This function is read-only and must not mutate `sb->current_page`, `sb->buf_used`, or journal replay state.

- [ ] **Step 5: Run tests**

Run:

```bash
build/bin/test_ftl_dump_rebuild
build/bin/test_superblock
```

Expected: pass.

- [ ] **Step 6: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c src/ftl/superblock.c tests/test_ftl_dump_rebuild.c
git commit -m "feat(ftl): replay journal mirror records during dump rebuild"
```

---

## Phase 4: TRIM Bitmap and Range Dump

### Task 9: Add TRIM bitmap tests

**Files:**
- Create: `tests/test_ftl_dump_trim.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing trim bitmap epoch test**

```c
#include "ftl/ftl_dump.h"
#include <assert.h>
#include <string.h>

static void test_trim_bitmap_clears_only_at_bitmap_epoch(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_trim_bitmap_header hdr;
    u64 bitmap_words[1];
    union ppn ppn;

    memset(&hdr, 0, sizeof(hdr));
    bitmap_words[0] = 1ULL << 4;
    hdr.base_lba = 0;
    hdr.lba_count = 64;
    hdr.bitmap_epoch = 100;
    hdr.bit_count = 64;
    hdr.word_bits = 64;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 4, 0x444, 90) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_trim_bitmap(&rebuild, &hdr, bitmap_words, 1) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 4, &ppn) == HFSSS_ERR_NOENT);

    assert(ftl_dump_rebuild_force_set(&rebuild, 4, 0x445, 101) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_trim_bitmap(&rebuild, &hdr, bitmap_words, 1) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 4, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x445);
    ftl_dump_rebuild_cleanup(&rebuild);
}

int main(void)
{
    test_trim_bitmap_clears_only_at_bitmap_epoch();
    return 0;
}
```

- [ ] **Step 2: Run and verify failure**

Run:

```bash
make build/bin/test_ftl_dump_trim
```

Expected: missing trim bitmap APIs.

### Task 10: Implement trim bitmap replay

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `src/ftl/ftl_dump.c`
- Modify: `tests/test_ftl_dump_trim.c`

- [ ] **Step 1: Add trim bitmap structs**

```c
struct ftl_dump_trim_bitmap_header {
    u64 base_lba;
    u64 lba_count;
    u64 bitmap_epoch;
    u64 bit_count;
    u32 word_bits;
    u32 flags;
};
```

- [ ] **Step 2: Add helper APIs**

```c
int ftl_dump_rebuild_force_set(struct ftl_dump_rebuild_ctx *ctx,
                               u64 lba, u64 ppn_raw, u64 sequence);

int ftl_dump_rebuild_apply_trim_bitmap(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_trim_bitmap_header *hdr,
    const u64 *bitmap_words,
    u64 word_count);
```

- [ ] **Step 3: Implement sequence-aware clearing**

Rules:

```text
if bit is set and entry.sequence <= bitmap_epoch, clear entry
if bit is set and entry.sequence > bitmap_epoch, keep entry
if bit is clear, do nothing
out-of-range bits are ignored and counted as skipped
```

- [ ] **Step 4: Run tests**

Run:

```bash
build/bin/test_ftl_dump_trim
build/bin/test_ftl_dump_rebuild
```

Expected: pass.

- [ ] **Step 5: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c tests/test_ftl_dump_trim.c Makefile
git commit -m "feat(ftl): rebuild mapping state from trim bitmap dumps"
```

### Task 11: Add trim range dump replay

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `src/ftl/ftl_dump.c`
- Modify: `tests/test_ftl_dump_trim.c`

- [ ] **Step 1: Add failing trim range ordering test**

```c
static void test_trim_range_sequence_vs_write_sequence(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_trim_range_record tr;
    union ppn ppn;

    memset(&tr, 0, sizeof(tr));
    tr.start_lba = 10;
    tr.length = 8;
    tr.sequence = 200;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 12, 0x1200, 199) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 13, 0x1300, 201) == HFSSS_OK);
    assert(ftl_dump_rebuild_apply_trim_ranges(&rebuild, &tr, 1) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, 12, &ppn) == HFSSS_ERR_NOENT);
    assert(ftl_dump_rebuild_lookup(&rebuild, 13, &ppn) == HFSSS_OK);
    assert(ppn.raw == 0x1300);
    ftl_dump_rebuild_cleanup(&rebuild);
}
```

- [ ] **Step 2: Add record and replay API**

```c
struct ftl_dump_trim_range_record {
    u64 sequence;
    u64 start_lba;
    u64 length;
    u32 flags;
};

int ftl_dump_rebuild_apply_trim_ranges(
    struct ftl_dump_rebuild_ctx *ctx,
    const struct ftl_dump_trim_range_record *records,
    u64 count);
```

- [ ] **Step 3: Implement replay**

For each LBA in `[start_lba, start_lba + length)`:

```text
clear only if record.sequence >= current entry.sequence
```

- [ ] **Step 4: Run tests**

Run:

```bash
build/bin/test_ftl_dump_trim
```

Expected: pass.

- [ ] **Step 5: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c tests/test_ftl_dump_trim.c
git commit -m "feat(ftl): replay trim range dumps during rebuild"
```

---

## Phase 5: P2L Derived Rebuild and Debug Comparison

### Task 12: Rebuild P2L from rebuilt L2P

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `src/ftl/ftl_dump.c`
- Modify: `tests/test_ftl_dump_rebuild.c`

- [ ] **Step 1: Add failing P2L rebuild test**

```c
static void test_p2l_rebuild_from_final_l2p(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    u64 lba;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 40, 0x4000, 10) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 41, 0x4001, 11) == HFSSS_OK);
    assert(ftl_dump_rebuild_p2l(&rebuild) == HFSSS_OK);
    assert(ftl_dump_rebuild_p2l_lookup(&rebuild, 0x4000, &lba) == HFSSS_OK);
    assert(lba == 40);
    assert(ftl_dump_rebuild_p2l_lookup(&rebuild, 0x4001, &lba) == HFSSS_OK);
    assert(lba == 41);
    ftl_dump_rebuild_cleanup(&rebuild);
}
```

- [ ] **Step 2: Add P2L derived structs**

```c
struct ftl_dump_p2l_entry {
    u64 ppn_raw;
    u64 lba;
    bool valid;
};
```

Add to rebuild context:

```c
struct ftl_dump_p2l_entry *p2l;
u64 p2l_capacity;
u64 p2l_collisions;
```

- [ ] **Step 3: Implement derived P2L**

Use open addressing. Rebuild scans all valid L2P entries and inserts `ppn_raw -> lba`.

- [ ] **Step 4: Run tests**

Run:

```bash
build/bin/test_ftl_dump_rebuild
```

Expected: pass.

- [ ] **Step 5: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c tests/test_ftl_dump_rebuild.c
git commit -m "feat(ftl): rebuild derived P2L from dump L2P state"
```

### Task 13: Add optional P2L debug dump comparison

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `src/ftl/ftl_dump.c`
- Modify: `tests/test_ftl_dump_rebuild.c`

- [ ] **Step 1: Add failing mismatch report test**

```c
static void test_p2l_debug_mismatch_is_reported_not_applied(void)
{
    struct ftl_dump_rebuild_ctx rebuild;
    struct ftl_dump_p2l_debug_record dbg;
    struct ftl_dump_rebuild_report report;
    u64 lba;

    memset(&dbg, 0, sizeof(dbg));
    dbg.ppn_raw = 0x5000;
    dbg.lba = 99;

    assert(ftl_dump_rebuild_init(&rebuild, 128) == HFSSS_OK);
    assert(ftl_dump_rebuild_force_set(&rebuild, 50, 0x5000, 10) == HFSSS_OK);
    assert(ftl_dump_rebuild_p2l(&rebuild) == HFSSS_OK);
    assert(ftl_dump_rebuild_compare_p2l_debug(&rebuild, &dbg, 1, &report) == HFSSS_OK);
    assert(report.p2l_debug_mismatches == 1);
    assert(ftl_dump_rebuild_p2l_lookup(&rebuild, 0x5000, &lba) == HFSSS_OK);
    assert(lba == 50);
    ftl_dump_rebuild_cleanup(&rebuild);
}
```

- [ ] **Step 2: Add debug record and report**

```c
struct ftl_dump_p2l_debug_record {
    u64 ppn_raw;
    u64 lba;
    u64 sequence;
    u32 flags;
};

struct ftl_dump_rebuild_report {
    u64 l2p_valid;
    u64 l2p_trimmed;
    u64 applied_records;
    u64 skipped_records;
    u64 p2l_entries;
    u64 p2l_collisions;
    u64 p2l_debug_mismatches;
    u64 crc_failures;
};
```

- [ ] **Step 3: Implement comparison**

P2L debug dump never changes rebuilt L2P/P2L. It only increments mismatch counters.

- [ ] **Step 4: Run tests**

Run:

```bash
build/bin/test_ftl_dump_rebuild
```

Expected: pass.

- [ ] **Step 5: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c tests/test_ftl_dump_rebuild.c
git commit -m "feat(ftl): compare optional P2L debug dump during rebuild"
```

---

## Phase 6: Live FTL Snapshot Export

### Task 14: Add live snapshot API

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `include/ftl/ftl.h`
- Modify: `src/ftl/ftl.c`
- Modify: `src/ftl/ftl_dump.c`
- Create: `tests/test_ftl_dump_live.c`
- Modify: `Makefile`

- [ ] **Step 1: Write failing live dump smoke test**

The test initializes a small FTL, writes two pages, trims one page, and dumps to memory:

```c
static void test_live_dump_contains_write_and_trim_state(void)
{
    struct ftl_dump_buffer buf;
    struct ftl_dump_rebuild_ctx rebuild;
    union ppn ppn;

    setup_small_ftl_with_one_live_and_one_trimmed_lba();
    assert(ftl_dump_live_to_buffer(&ftl, FTL_DUMP_INCLUDE_L2P |
                                        FTL_DUMP_INCLUDE_TRIM,
                                   &buf) == HFSSS_OK);
    assert(ftl_dump_rebuild_from_buffer(&rebuild, buf.data, buf.len) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, live_lba, &ppn) == HFSSS_OK);
    assert(ftl_dump_rebuild_lookup(&rebuild, trimmed_lba, &ppn) == HFSSS_ERR_NOENT);
}
```

- [ ] **Step 2: Add request and buffer types**

```c
enum ftl_dump_flags {
    FTL_DUMP_INCLUDE_L2P = 1u << 0,
    FTL_DUMP_INCLUDE_MULTI_LEVEL_MAP = 1u << 1,
    FTL_DUMP_INCLUDE_MAP_LOG = 1u << 2,
    FTL_DUMP_INCLUDE_SB_JOURNAL = 1u << 3,
    FTL_DUMP_INCLUDE_TRIM = 1u << 4,
    FTL_DUMP_INCLUDE_P2L_DEBUG = 1u << 5,
};

struct ftl_dump_buffer {
    u8 *data;
    u64 len;
    u64 cap;
};

int ftl_dump_live_to_buffer(struct ftl_ctx *ctx, u32 flags,
                            struct ftl_dump_buffer *out);
void ftl_dump_buffer_cleanup(struct ftl_dump_buffer *buf);
```

- [ ] **Step 3: Snapshot consistency rule**

For current legacy mapping:

```text
take ctx->lock
copy bounded snapshot metadata and stable map/journal references
release ctx->lock
```

The lock is a metadata freeze, not a serialization window. The implementation must not hold `ctx->lock` while writing the final dump buffer for a large L2P image. Under the lock, copy only bounded metadata or capture stable page pointers/references needed for a consistent snapshot; release the lock before CRC calculation, section encoding, file IO, or any O(total_lbas) serialization. If a flat legacy map requires a deep copy under lock, gate that path to debug or small-capacity configurations and return `HFSSS_ERR_NOTSUP` for large configurations until a page/pointer snapshot path exists.

For future single-mutation-worker map:

```text
enqueue dump barrier to mutation worker
worker returns snapshot descriptor at one sequence
```

The mutation-worker barrier follows the same rule: it returns a snapshot descriptor or bounded buffer assembled from bounded critical sections. Heavy serialization runs outside the mutation worker.

This phase implements the legacy lock path and leaves the mutation-worker barrier path behind a helper stub that returns `HFSSS_ERR_NOTSUP` until the single FTL refactor lands.

- [ ] **Step 4: Run tests**

Run:

```bash
build/bin/test_ftl_dump_live
build/bin/test_ftl_dump_rebuild
make test
```

Expected: pass.

- [ ] **Step 5: Commit**

```bash
git add include/ftl/ftl_dump.h include/ftl/ftl.h src/ftl/ftl.c src/ftl/ftl_dump.c tests/test_ftl_dump_live.c Makefile
git commit -m "feat(ftl): add live FTL dump snapshot API"
```

---

## Phase 7: Offline Tool and Reports

### Task 15: Add local dump tool

**Files:**
- Create: `tools/ftl_dump_tool.c`
- Modify: `Makefile`
- Create: `tests/test_ftl_dump_tool.sh`

- [ ] **Step 1: Add CLI contract**

CLI shape:

```bash
build/bin/ftl-dump-tool inspect dump.ftld
build/bin/ftl-dump-tool rebuild dump.ftld --summary /tmp/rebuild.json
build/bin/ftl-dump-tool compare-p2l dump.ftld --summary /tmp/p2l.json
```

- [ ] **Step 2: Write shell smoke test**

`tests/test_ftl_dump_tool.sh`:

```bash
#!/usr/bin/env bash
set -euo pipefail

BIN="${1:-build/bin/ftl-dump-tool}"
TMP="${TMPDIR:-/tmp}/hfsss-ftl-dump-tool.$$"
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT

"$BIN" --help > "$TMP/help.txt"
grep -q "inspect" "$TMP/help.txt"
grep -q "rebuild" "$TMP/help.txt"
```

- [ ] **Step 3: Implement CLI skeleton**

`--help` prints commands and exits 0. Unknown command exits non-zero.

- [ ] **Step 4: Wire inspect/rebuild**

`inspect` validates sections and prints:

```text
magic
version
section_count
snapshot_sequence
section type/count/crc status
```

`rebuild` runs the rebuild engine and writes JSON summary.

- [ ] **Step 5: Run tests**

Run:

```bash
make build/bin/ftl-dump-tool
bash tests/test_ftl_dump_tool.sh build/bin/ftl-dump-tool
```

Expected: pass.

- [ ] **Step 6: Commit**

```bash
git add tools/ftl_dump_tool.c tests/test_ftl_dump_tool.sh Makefile
git commit -m "feat(tools): add FTL dump inspect and rebuild tool"
```

### Task 16: Add rebuild report JSON

**Files:**
- Modify: `include/ftl/ftl_dump.h`
- Modify: `src/ftl/ftl_dump.c`
- Modify: `tools/ftl_dump_tool.c`
- Modify: `tests/test_ftl_dump_tool.sh`

- [ ] **Step 1: Add report JSON test**

The shell test creates a small dump fixture through a test helper or bundled generated file and runs:

```bash
"$BIN" rebuild "$TMP/sample.ftld" --summary "$TMP/rebuild.json"
grep -q '"l2p_valid"' "$TMP/rebuild.json"
grep -q '"p2l_debug_mismatches"' "$TMP/rebuild.json"
grep -q '"crc_failures"' "$TMP/rebuild.json"
```

- [ ] **Step 2: Implement JSON writer**

Add:

```c
int ftl_dump_rebuild_report_json(const struct ftl_dump_rebuild_report *report,
                                 char *buf, u64 buf_len);
```

Output keys:

```json
{
  "l2p_valid": 0,
  "l2p_trimmed": 0,
  "applied_records": 0,
  "skipped_records": 0,
  "p2l_entries": 0,
  "p2l_collisions": 0,
  "p2l_debug_mismatches": 0,
  "crc_failures": 0
}
```

- [ ] **Step 3: Run tests**

Run:

```bash
bash tests/test_ftl_dump_tool.sh build/bin/ftl-dump-tool
build/bin/test_ftl_dump_rebuild
```

Expected: pass.

- [ ] **Step 4: Commit**

```bash
git add include/ftl/ftl_dump.h src/ftl/ftl_dump.c tools/ftl_dump_tool.c tests/test_ftl_dump_tool.sh
git commit -m "feat(ftl): emit JSON rebuild reports for dump analysis"
```

---

## Phase 8: Final Validation

### Task 17: Full validation and coverage

**Files:**
- No required source changes unless validation finds gaps.

- [ ] **Step 1: Run targeted dump tests**

Run:

```bash
build/bin/test_ftl_dump_format
build/bin/test_ftl_dump_rebuild
build/bin/test_ftl_dump_trim
build/bin/test_ftl_dump_live
bash tests/test_ftl_dump_tool.sh build/bin/ftl-dump-tool
```

Expected: all exit 0.

- [ ] **Step 2: Run FTL regression tests**

Run:

```bash
build/bin/test_ftl
build/bin/test_superblock
build/bin/test_data_superblock
build/bin/test_gc_mt
build/bin/test_power_cycle
```

Expected: all exit 0. `test_power_cycle` must not require any new dump behavior.

- [ ] **Step 3: Run full suite**

Run:

```bash
make test
```

Expected: exit 0.

- [ ] **Step 4: Run coverage**

Run:

```bash
make coverage-clean
make coverage-ut
bash scripts/coverage/ratchet_check.sh
```

Expected:

```text
coverage-ut exits 0
ratchet check passes
new ftl_dump module has targeted line/branch coverage
overall line coverage stays at or above current project target
```

- [ ] **Step 5: Run whitespace check**

Run:

```bash
git diff --check
```

Expected: no output and exit 0.

- [ ] **Step 6: Commit validation-only test changes if any**

```bash
git add tests Makefile
git commit -m "test(ftl): cover dump rebuild diagnostics"
```

---

## Completion Criteria

The feature is complete when:

1. Dump file format is versioned and CRC-validated.
2. Flat L2P dump and rebuild are implemented.
3. Multi-level mapping directory/page dump and rebuild are implemented.
4. Ordered map mutation log replay is implemented.
5. Persistent journal mirror replay is implemented.
6. TRIM bitmap replay is sequence-aware.
7. TRIM range replay resolves write-after-trim and trim-after-write ordering.
8. P2L is rebuilt from final L2P state.
9. Optional P2L debug dump is compared and reported, never applied as authority.
10. Live dump API can capture legacy mapping state without changing normal checkpoint/recovery.
11. Local CLI can inspect and rebuild dump files.
12. Rebuild report exposes valid mappings, skipped records, CRC failures, P2L collisions, and P2L debug mismatches.
13. Normal power path remains unchanged.
14. `make test` and coverage ratchet pass.

---

## Open Follow-Up Designs

These are deliberately not part of this plan:

1. Boot-time recovery from FTL dump files.
2. UPLP emergency flush integration.
3. NAND OOB full-media scan rebuild.
4. Visual dashboard for dump/rebuild timelines.
5. Cross-version dump migration beyond version 1.
