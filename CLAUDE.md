# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview
HFSSS (High Fidelity Full-Stack SSD Simulator) is a complete SSD simulation project that includes full-stack simulation from PCIe/NVMe interface to NAND Flash media.

## Working Method
- Explain the approach before implementing.
- If requirements are ambiguous, high-risk, or high-impact, clarify and wait for approval before writing any code.
- In Plan mode, write proposals only — no code.
- Stick to Spec Coding; no Vibe Coding.
- Prioritize iteration using /loop.
- Run /simplify when done.

## Coding Style
- C style with Google Coding Style:https://google.github.io/styleguide/cppguide.html

## Coding Rules

- Only English is allowed in code.
- Specs must not rely on line numbers to locate code.
- Do not write process-oriented explanations in comments.
- Prefer conceptual descriptions to locate code; avoid "file path + line number."

## Decomposition & Scope Control

- Break tasks into loosely coupled, independently verifiable subtasks; use /batch when necessary.
- Any process that repeats 3 times should be formalized as a Skill.

## Quality Requirements

- In the early stages of a project, keep only the minimum necessary quality standards: runnable, verifiable, and rollback-able.
- Prioritize making critical paths and high-risk changes verifiable.
- When handling bugs: reproduce first, then fix and verify.

## Error Correction & Collaboration

- When corrected, identify the root cause and improve your approach; for recurring issues, formalize them into explicit rules.
- Separate implementation from review: complete the proposal or code first, then review it independently.

## Prohibited

- Never use /init.
- CLAUDE.md should be written based on the project's actual needs — do not copy generic templates.
- Avoid terms that describe development progress (FIXED, Step, Week, Section, Phase, AC-x, etc.) in code comments, commit messages, or PR bodies.
- Avoid AI tool names (e.g. Codex, Claude, Grok, Gemini, …) in code comments, git commit messages (including authorship), or PR bodies.

## Build Commands
- `make all` - Build all libraries and test programs
- `make test` - Build and run all tests
- `make clean` - Clean build directory

## CI/CD
GitHub Actions is set up to automatically build and test on every push and pull request.

## Project Structure
```
.
├── include/           # Header files
│   ├── common/       # Common service headers
│   ├── media/        # Media simulation headers
│   ├── hal/          # HAL headers
│   ├── ftl/          # FTL headers
│   ├── controller/   # Controller headers
│   ├── pcie/         # PCIe/NVMe headers
│   └── sssim.h       # Top-level interface
├── src/              # Source code
├── tests/            # Test files
├── docs/             # Design documents
└── Makefile          # Build system
```

## Test Status
All 1,750+ test assertions pass as of the latest build (1,150+ unit tests + 616 system tests).

## Diagnostics

### HFSSS_TRACE_IO_ERR
Env-gated single-line trace at every error-return site on the I/O path
(`include/common/io_err_trace.h`). Enable with `HFSSS_TRACE_IO_ERR=1`;
default off, getenv result cached so the on/off path costs one relaxed
load. Sites cover FTL (`ftl_{read,write,trim}_page_mt`), HAL
(`hal_nand_program_sync`), media (`media_nand_program`), and NBD
(`nbd_async_cq` EIO emit). Useful for localizing concurrency races at
FTL/HAL/media/NBD boundaries. Output goes to stderr; QEMU blackbox runs
capture it in the NBD server log.

### HFSSS_FAST_TIMING
Env gate in `src/media/cmd_engine.c` for NAND array-busy / EAT wall waits.
Set `HFSSS_FAST_TIMING=1` to skip `sched_yield` busy-spins on program/erase
budgets while still advancing EAT timestamps (ordering preserved). Default
off for honest wall latency (blackbox / perf KPI). `make systest` exports
`HFSSS_FAST_TIMING=1` by default so GC integrity cases finish; override with
`HFSSS_FAST_TIMING=0`. Related: `HFSSS_SYSTEST_OVERWRITE_SEC` bounds DI/WL
overwrite phases (default 30s). Cache is process-lifetime; tests that flip
the env mid-process call `nand_cmd_engine_reset_fast_timing_cache_for_testing()`.

### HFSSS_DIE_DISP_FORCE_BUSY / HFSSS_DIE_DISP_NOTIFIER_DELAY_NS
Two env-gated stress knobs for the FTL die-busy wait-queue dispatcher
(`src/ftl/die_dispatcher.c`). Both default off; getenv result cached
behind a relaxed atomic so unset builds pay one relaxed load.

`HFSSS_DIE_DISP_FORCE_BUSY=N` (0..100) injects N% spurious BUSY on the
dispatcher wake path: `die_dispatcher_wait` returns ETIMEDOUT instead of
0 on the chosen fraction of wakes, forcing the FTL retry loop to
re-queue. Verifies the re-queue path under contention without needing
real die contention to reproduce.

`HFSSS_DIE_DISP_NOTIFIER_DELAY_NS=K` sleeps K nanoseconds inside
`die_dispatcher_on_die_ready` between dequeue and `cv_signal`. Widens
the wake-to-resubmit window; correctness must hold for arbitrary K
(no missed-wakeup window exists by design — this knob proves it).

Used together in CI runs to stress the dispatcher's correctness invariants
without changing release semantics.
